// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "proofs/row_shapes_text.h"

#include <linux/fuse.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "fusewire/decoder_reference.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

// FUSE_COPY_FILE_RANGE_64 as kFuseCopyFileRange64.
std::string ConstantName(std::string_view op) {
  std::string name = "k";
  for (std::string_view word : absl::StrSplit(op, '_', absl::SkipEmpty())) {
    std::string lower = absl::AsciiStrToLower(word);
    lower[0] = absl::ascii_toupper(static_cast<unsigned char>(lower[0]));
    absl::StrAppend(&name, lower);
  }
  return name;
}

std::string_view KindName(RowItemKind kind) {
  // In the order of the enumerators (kStruct, kString, kPayload, kExtension,
  // kUnsaid).
  static constexpr std::array<std::string_view, 5> kNames = {
      "kStruct", "kString", "kPayload", "kExtension", "kUnsaid"};
  static_assert(static_cast<size_t>(RowItemKind::kUnsaid) + 1 == kNames.size());
  return kNames[static_cast<size_t>(kind)];
}

// The text between `key` and the next `]` or end of `field`: `op=3[FUSE_X]`.
std::string_view OpName(std::string_view field) {
  size_t open = field.find('[');
  size_t close = field.find(']');
  if (open == std::string_view::npos || close == std::string_view::npos) {
    return "";
  }
  return field.substr(open + 1, close - open - 1);
}

constexpr std::string_view kOpField = "op=";
constexpr std::string_view kInField = "in=";
constexpr std::string_view kOpcodeField = "opcode=";
constexpr std::string_view kGuardField = "guard=";

// The two kinds of the table's "rows naming no opcode", both of fuse_file_put:
// the object is sent as it was made, or with an OPEN's reply in it. No op's
// shape, so none is given; the opcode is no op fusewire serves
// (decoder_check_test checks that for each row). A kind not named here is an
// error: it would hide a shape.
bool IsKnownUnnamedOpcode(std::string_view field) {
  return field == "opcode=0[never stored]" ||
         field == "opcode=any[fuse_open_out.open_flags]";
}

// A shape that a kernel sends, and its row.
struct DerivedRow {
  uint32_t opcode = 0;
  std::string op;
  RowShape shape;
  bool first_is_empty = false;  // it has no first argument, or one of no bytes
  std::string_view guard;
  // The payload of no bytes that the guard says the request has.
  std::optional<RowItem> no_bytes;
  std::string_view line;
};

// What the fields of a derived row say of its shape.
struct Fields {
  uint32_t opcode = 0;
  std::string op;
  std::string_view in;
  std::string_view guard;
  bool names_no_op = false;
};

// `caller=` and `compat=` may or may not stand between the fields.
absl::StatusOr<Fields> ReadFields(std::string_view line,
                                  const std::vector<std::string_view> &fields) {
  Fields read;
  for (std::string_view field : fields) {
    if (field.starts_with(kOpField)) {
      std::string_view number = field.substr(kOpField.size());
      if (absl::SimpleAtoi(number.substr(0, number.find('[')), &read.opcode)) {
        read.op = OpName(field);
      }
    }
    if (field.starts_with(kInField)) read.in = field.substr(kInField.size());
    if (field.starts_with(kGuardField)) {
      read.guard = field.substr(kGuardField.size());
    }
    if (!field.starts_with(kOpcodeField)) continue;
    if (!IsKnownUnnamedOpcode(field)) {
      return InvalidArgumentErrorBuilder()
             << "a row naming no opcode of an unknown kind: " << line;
    }
    read.names_no_op = true;
  }
  return read;
}

// The shape of a derived row, or none for a row that names no opcode; an error
// for a row that would hide a shape.
absl::StatusOr<std::optional<DerivedRow>> ReadRow(
    std::string_view line, const std::vector<std::string_view> &fields) {
  ASSIGN_OR_RETURN(Fields read, ReadFields(line, fields));
  if (read.names_no_op) return std::nullopt;
  if (read.op.empty() || read.in.empty() || read.guard.empty()) {
    return InvalidArgumentErrorBuilder()
           << "a derived row with no op=, no in= or no guard=: " << line;
  }
  absl::StatusOr<RowShape> shape = ParseRowShape(read.in);
  if (!shape.ok()) {
    return InvalidArgumentErrorBuilder()
           << "a derived row ParseRowShape refuses (" << read.op
           << "): " << read.in << ": " << shape.status();
  }
  return DerivedRow{
      .opcode = read.opcode,
      .op = read.op,
      .shape = *shape,
      .first_is_empty = read.in == "-" || absl::StartsWith(read.in, "0["),
      .guard = read.guard,
      .no_bytes = std::nullopt,
      .line = line};
}

// What the rows of a release say that decides which of its shapes come.
struct Kernel {
  std::string name;
  std::vector<DerivedRow> rows;
  // Of each field of the connection that the answer to INIT may set, whether
  // one of the daemon's answers does.
  absl::btree_map<std::string, bool> set_by_init;
  bool minor_is_the_answers = false;
  bool has_compat = false;
  // How many of a request's first arguments the ring has in `op_in`; the others
  // are in the payload. One for each way to put it there.
  absl::btree_set<size_t> in_op_in;
};

// Whether an answer of the daemon may meet `when`, `(A && B) || (C)`. It may
// not where each part needs a flag that the daemon never grants; a part that
// this knows nothing of may hold.
bool MayHold(std::string_view when, const InitAnswers &answers) {
  // The flags that a guard leads to. One that is missing may be granted.
  static constexpr auto kFlags =
      std::to_array<std::pair<std::string_view, uint64_t>>(
          {{"FUSE_SETXATTR_EXT", FUSE_SETXATTR_EXT}});
  absl::ConsumePrefix(&when, "if ");
  auto never_granted = [&](std::string_view condition) {
    while (absl::ConsumePrefix(&condition, "(")) {
    }
    while (absl::ConsumeSuffix(&condition, ")")) {
    }
    return absl::c_any_of(kFlags, [&](const auto &flag) {
      return condition == flag.first && (answers.granted & flag.second) == 0;
    });
  };
  return absl::c_any_of(
      absl::StrSplit(when, " || "), [&](std::string_view part) {
        return absl::c_none_of(absl::StrSplit(part, " && "), never_granted);
      });
}

// `init sets FILE:FUNC | STRUCT.FIELD=VALUE | always`, or `if WHEN` last.
absl::Status ReadInitSets(std::string_view line,
                          const std::vector<std::string_view> &fields,
                          const InitAnswers &answers, Kernel &kernel) {
  constexpr size_t kFewestParts = 3;  // a VALUE may have ` | ` in it
  if (fields.size() < kFewestParts) {
    return InvalidArgumentErrorBuilder()
           << "an `init sets` row this cannot read: " << line;
  }
  std::pair<std::string_view, std::string_view> set =
      absl::StrSplit(fields[1], absl::MaxSplits('=', 1));
  if (absl::EndsWith(set.first, ".minor")) {
    if (set.second != "fuse_init_out.minor" || fields.back() != "always") {
      return InvalidArgumentErrorBuilder()
             << "a minor that is not the one of the answer: " << line;
    }
    kernel.minor_is_the_answers = true;
  }
  bool &may_be_set = kernel.set_by_init[set.first];
  may_be_set = may_be_set || MayHold(fields.back(), answers);
  return absl::OkStatus();
}

// `FILE:FUNC compat minor < 4;9;12`: below which minors the kernel rewrites a
// request after its row. Each has to be no more than the daemon's.
absl::Status ReadCompat(std::string_view line, const InitAnswers &answers,
                        Kernel &kernel) {
  constexpr std::string_view kMinors = " compat minor < ";
  size_t at = line.find(kMinors);
  bool rewrites = at == std::string_view::npos;
  if (!rewrites) {
    std::string_view minors = line.substr(at + kMinors.size());
    rewrites = absl::c_any_of(
        absl::StrSplit(minors, ';'), [&](std::string_view minor) {
          uint32_t below = 0;
          return !absl::SimpleAtoi(minor, &below) || answers.minor < below;
        });
  }
  if (rewrites) {
    return InvalidArgumentErrorBuilder()
           << "a kernel may rewrite what it sends at minor " << answers.minor
           << ": " << kernel.name << " " << line;
  }
  kernel.has_compat = true;
  return absl::OkStatus();
}

// `ring FILE:FUNC | in_out=in.h | op_in=... | payload=... | ...`.
absl::Status ReadRing(std::string_view line, Kernel &kernel) {
  if (absl::StrContains(line,
                        " | in_out=in.h | op_in=in_args[0], where it has "
                        "a size | payload=in_args[1] and on")) {
    kernel.in_op_in.insert(1);
  } else if (absl::StrContains(
                 line,
                 " | in_out=in.h | op_in=- | payload=in_args[0] and on")) {
    kernel.in_op_in.insert(0);
  } else {
    return InvalidArgumentErrorBuilder()
           << "a `ring` row this cannot read: " << line;
  }
  return absl::OkStatus();
}

absl::StatusOr<Kernel> ReadKernel(const ReleaseTable &table,
                                  const InitAnswers &answers) {
  Kernel kernel;
  kernel.name = Name(table.releases.front());
  for (std::string_view line : table.rows) {
    std::vector<std::string_view> fields = absl::StrSplit(line, " | ");
    if (absl::EndsWith(fields[0], " derived")) {
      ASSIGN_OR_RETURN(std::optional<DerivedRow> row, ReadRow(line, fields));
      if (row.has_value()) kernel.rows.push_back(*std::move(row));
    } else if (absl::StartsWith(line, "init sets ")) {
      RETURN_IF_ERROR(ReadInitSets(line, fields, answers, kernel));
    } else if (absl::StrContains(line, " compat ")) {
      RETURN_IF_ERROR(ReadCompat(line, answers, kernel));
    } else if (absl::StartsWith(line, "ring ")) {
      RETURN_IF_ERROR(ReadRing(line, kernel));
    }
  }
  std::string_view lacks;
  if (kernel.rows.empty()) lacks = "what it sends";
  if (!kernel.minor_is_the_answers) lacks = "the minor that INIT sets";
  if (!kernel.has_compat) lacks = "what it rewrites for a minor";
  if (kernel.in_op_in.empty()) lacks = "where its ring puts a request";
  if (!lacks.empty()) {
    return InvalidArgumentErrorBuilder()
           << kernel.name << " lacks the rows of " << lacks;
  }
  return kernel;
}

// Whether the request of `row` may come where `literal`, one of its guard, has
// to hold.
absl::StatusOr<bool> MayComeWhere(std::string_view literal,
                                  const Kernel &kernel,
                                  const InitAnswers &answers, DerivedRow &row) {
  if (literal == "-" || literal == "opaque") return true;
  std::string_view asked = literal;
  bool negated =
      absl::ConsumePrefix(&asked, "!(") && absl::ConsumeSuffix(&asked, ")");
  std::string_view minor = asked;
  uint32_t below = 0;
  if (absl::ConsumePrefix(&minor, "fuse_conn.minor < ") &&
      absl::SimpleAtoi(minor, &below)) {
    return (answers.minor < below) != negated;
  }
  if (absl::StartsWith(asked, "fuse_conn.") && !absl::StrContains(asked, ' ')) {
    // No flag has to be granted, so each field may also be as it was.
    auto set = kernel.set_by_init.find(asked);
    return negated || set == kernel.set_by_init.end() || set->second;
  }
  if (absl::ConsumePrefix(&asked, "arg0.") && !row.shape.items.empty()) {
    std::optional<RowItem> counted =
        PayloadCountedBy(asked, row.shape.items.front());
    // One that has bytes may come, and the shape is kept for no bytes too.
    if (negated) row.no_bytes = counted;
    if (counted.has_value()) return true;
  }
  return InvalidArgumentErrorBuilder()
         << "a guard this cannot read, `" << literal << "`: " << row.line;
}

absl::StatusOr<bool> MayCome(const Kernel &kernel, const InitAnswers &answers,
                             DerivedRow &row) {
  bool comes = true;
  for (std::string_view literal : absl::StrSplit(row.guard, " && ")) {
    ASSIGN_OR_RETURN(bool may, MayComeWhere(literal, kernel, answers, row));
    comes = comes && may;
  }
  return comes;
}

// The requests of one opcode that may come. Those with an extension are sent
// with `total_extlen` not 0, which the header's check refuses for every opcode:
// they are counted, not given.
struct Sent {
  std::string op;
  std::vector<DerivedRow> plain;
  std::vector<RowShape> extension;
  // How many items of the shape the ring may have in `op_in`.
  absl::btree_set<size_t> in_op_in;
};

void Add(DerivedRow row, const Kernel &kernel, Sent &sent) {
  sent.op = row.op;
  if (absl::c_any_of(row.shape.items, [](const RowItem &item) {
        return item.kind == RowItemKind::kExtension;
      })) {
    if (!absl::c_linear_search(sent.extension, row.shape)) {
      sent.extension.push_back(std::move(row.shape));
    }
  } else {
    for (size_t arguments : kernel.in_op_in) {
      sent.in_op_in.insert(row.first_is_empty ? 0 : arguments);
    }
    sent.plain.push_back(std::move(row));
  }
}

// Whether `row` is `other` with no bytes in its last payload.
bool IsWithNoBytes(const DerivedRow &row, const DerivedRow &other) {
  if (!row.no_bytes.has_value()) return false;
  RowShape whole = row.shape;
  whole.items.push_back(*row.no_bytes);
  return whole == other.shape;
}

// The one shape that all of `rows` have.
absl::StatusOr<RowShape> OneShape(const std::vector<DerivedRow> &rows) {
  const DerivedRow &one =
      *absl::c_max_element(rows, [](const DerivedRow &a, const DerivedRow &b) {
        return a.shape.items.size() < b.shape.items.size();
      });
  for (const DerivedRow &row : rows) {
    if (row.shape == one.shape || IsWithNoBytes(row, one)) continue;
    return InvalidArgumentErrorBuilder()
           << "two shapes of " << one.op << " may come: " << one.line
           << "\nand: " << row.line;
  }
  return one.shape;
}

// The array of one shape: `kFuseGetattrShape`.
std::string ShapeArray(const std::string &name, const RowShape &shape) {
  std::vector<std::string> items;
  items.reserve(shape.items.size());
  for (const RowItem &item : shape.items) {
    items.push_back(absl::StrCat("{.kind = RowItemKind::", KindName(item.kind),
                                 ", .size = ", item.size,
                                 ", .count_at = ", item.count_at, "}"));
  }
  return absl::StrCat("inline constexpr std::array<RowItem, ",
                      shape.items.size(), "> ", name, "Shape = {{",
                      absl::StrJoin(items, ", "), "}};\n");
}

// The header of the shapes' `arrays`, and of a `case` for each opcode: in the
// one switch to say that it is sent, and in the other for its shape.
std::string HeaderText(std::string_view arrays, std::string_view sent_cases,
                       std::string_view shape_cases,
                       std::string_view ring_cases) {
  return absl::StrCat(
      R"(// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Generated by table_header_gen from kernel/extract: do not edit.
#ifndef PROOFS_ROW_SHAPES_H_
#define PROOFS_ROW_SHAPES_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "fusewire/decoder_reference.h"

namespace dcfs {

)",
      arrays, R"(
// Whether any kernel sends fusewire the opcode `op`, with no extension.
constexpr bool IsSentByAnyKernel(uint32_t op) {
  switch (op) {
)",
      sent_cases, R"(      return true;
    default:
      return false;
  }
}

// The shape of each request `op` that any kernel sends fusewire, with no
// extension: none has another.
constexpr std::span<const RowItem> ShapeFromAnyKernel(uint32_t op) {
  switch (op) {
)",
      shape_cases, R"(    default:
      return {};
  }
}

// How many items of that shape a ring has in `op_in`, one after the other, and
// none of them in the payload: one number for each way that any kernel has.
constexpr std::span<const size_t> InOpInByAnyKernel(uint32_t op) {
  switch (op) {
)",
      ring_cases, R"(    default:
      return {};
  }
}

}  // namespace dcfs

#endif  // PROOFS_ROW_SHAPES_H_
)");
}

}  // namespace

absl::StatusOr<std::string> RowShapesHeader(
    std::span<const ReleaseTable> tables, const InitAnswers &answers) {
  absl::btree_map<uint32_t, Sent> requests;
  for (const ReleaseTable &table : tables) {
    ASSIGN_OR_RETURN(Kernel kernel, ReadKernel(table, answers));
    for (DerivedRow &row : kernel.rows) {
      ASSIGN_OR_RETURN(bool comes, MayCome(kernel, answers, row));
      if (comes) Add(row, kernel, requests[row.opcode]);
    }
  }
  if (requests.empty()) {
    return InvalidArgumentErrorBuilder() << "no kernel sends anything";
  }
  std::string arrays;
  std::string sent_cases;
  std::string shape_cases;
  std::string ring_cases;
  for (const auto &[opcode, sent] : requests) {
    std::string name = ConstantName(sent.op);
    absl::StrAppend(&arrays, "inline constexpr size_t ", name,
                    "ExtensionShapes = ", sent.extension.size(), ";\n");
    if (sent.plain.empty()) continue;
    ASSIGN_OR_RETURN(RowShape shape, OneShape(sent.plain));
    absl::StrAppend(&arrays, ShapeArray(name, shape),
                    "inline constexpr std::array<size_t, ",
                    sent.in_op_in.size(), "> ", name, "InOpIn = {{",
                    absl::StrJoin(sent.in_op_in, ", "), "}};\n");
    std::string label =
        absl::StrCat("    case ", opcode, ":  // ", sent.op, "\n");
    absl::StrAppend(&sent_cases, label);
    absl::StrAppend(&shape_cases, label, "      return ", name, "Shape;\n");
    absl::StrAppend(&ring_cases, label, "      return ", name, "InOpIn;\n");
  }
  return HeaderText(arrays, sent_cases, shape_cases, ring_cases);
}

}  // namespace dcfs
