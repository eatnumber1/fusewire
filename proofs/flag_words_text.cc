// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "proofs/flag_words_text.h"

#include <linux/fuse.h>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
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
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

// What one kernel's rows say.
struct Kernel {
  // Of each field of a struct, the functions that its `field` row names, and a
  // function without a name if the row names none and does not say `is 0`.
  absl::btree_map<std::string, absl::btree_set<std::string>> fields;
  // What each function stores, by the field and the function.
  absl::btree_map<std::pair<std::string, std::string>, std::string> stores;
  // Whether fuse_conn.atomic_o_trunc may be set.
  bool keeps_o_trunc = true;
};

// The bits that may be set, by the field.
using Words = absl::btree_map<std::string, uint64_t>;

// Whether an INIT without FUSE_ATOMIC_O_TRUNC leaves atomic_o_trunc 0: there
// are rows that set it, and each asks for the flag.
bool IsSetByTheFlagAlone(const ReleaseTable &table) {
  bool is_set = false;
  for (std::string_view row : table.rows) {
    if (!absl::StartsWith(row, "init sets ") ||
        !absl::StrContains(row, " | fuse_conn.atomic_o_trunc=")) {
      continue;
    }
    is_set = true;
    std::vector<std::string_view> parts = absl::StrSplit(row, " | ");
    std::string_view when = parts.back();
    if (!absl::ConsumePrefix(&when, "if ") || absl::StrContains(row, "||") ||
        !absl::c_linear_search(
            std::vector<std::string_view>(absl::StrSplit(when, " && ")),
            "FUSE_ATOMIC_O_TRUNC")) {
      return false;
    }
  }
  return is_set;
}

// `field STRUCT.FIELD is 0`, or `... or stored | by=FUNC, FUNC | as=...`.
void ReadField(std::string_view row, Kernel &kernel) {
  std::vector<std::string_view> parts = absl::StrSplit(row, " | ");
  std::vector<std::string_view> words = absl::StrSplit(parts[0], ' ');
  if (words.size() < 2) return;
  absl::btree_set<std::string> &by = kernel.fields[words[1]];
  if (!absl::EndsWith(row, " is 0") && !absl::StrContains(row, " | by=")) {
    by.emplace("");
  }
  for (std::string_view part : parts) {
    if (!absl::ConsumePrefix(&part, "by=")) continue;
    for (std::string_view function : absl::StrSplit(part, ", ")) {
      by.emplace(function);
    }
  }
}

absl::StatusOr<Kernel> ReadKernel(const ReleaseTable &table, uint64_t granted) {
  Kernel kernel;
  kernel.keeps_o_trunc =
      (granted & FUSE_ATOMIC_O_TRUNC) != 0 || !IsSetByTheFlagAlone(table);
  for (std::string_view row : table.rows) {
    if (absl::StartsWith(row, "field ")) ReadField(row, kernel);
    std::pair<std::string_view, std::string_view> by =
        absl::StrSplit(row, absl::MaxSplits(" stores ", 1));
    std::pair<std::string_view, std::string_view> stored =
        absl::StrSplit(by.second, absl::MaxSplits(" as ", 1));
    if (stored.second.empty() || absl::StrContains(by.first, ' ')) continue;
    if (!kernel.stores
             .emplace(
                 std::pair(std::string(stored.first), std::string(by.first)),
                 stored.second)
             .second) {
      return InvalidArgumentErrorBuilder()
             << Name(table.releases.front()) << " has two rows of what "
             << by.first << " stores in " << stored.first;
    }
  }
  if (kernel.fields.empty()) {
    return InvalidArgumentErrorBuilder()
           << Name(table.releases.front()) << " has no row of a field";
  }
  return kernel;
}

// FLAG of `C ? FLAG : 0`, and any other text as it is.
std::string_view WithoutCondition(std::string_view text) {
  size_t condition = text.find(" ? ");
  if (condition != std::string_view::npos &&
      absl::ConsumeSuffix(&text, " : 0")) {
    text.remove_prefix(condition + std::string_view(" ? ").size());
  }
  return text;
}

// The bits of one store: |= `FLAG`, which is `(1 << N)`, with or without the
// `|=`, and ` when ` after it. FLAG and its number may both be `C ? ... : 0`.
// None for what is not a flag.
std::optional<uint64_t> BitsOfStore(std::string_view store) {
  if (store == "`0`" || absl::StartsWith(store, "&= ")) return 0;
  absl::ConsumePrefix(&store, "|= `");
  absl::ConsumePrefix(&store, "`");
  std::pair<std::string_view, std::string_view> flag =
      absl::StrSplit(store, absl::MaxSplits("`, which is `", 1));
  std::pair<std::string_view, std::string_view> value =
      absl::StrSplit(flag.second, absl::MaxSplits('`', 1));
  std::string_view bit = WithoutCondition(value.first);
  uint32_t shift = 0;
  if (absl::StrContains(WithoutCondition(flag.first), ' ') ||
      !absl::ConsumePrefix(&bit, "(1 << ") || !absl::ConsumeSuffix(&bit, ")") ||
      !absl::SimpleAtoi(bit, &shift) ||
      shift >= std::numeric_limits<uint64_t>::digits ||
      !(value.second.empty() || absl::StartsWith(value.second, " when "))) {
    return std::nullopt;
  }
  return uint64_t{1} << shift;
}

// Whether `store`, of fuse_send_open, comes only with O_TRUNC in the `flags` of
// its struct, where the function has taken that away. Any other text of either
// is taken to say no.
bool NeedsOTrunc(std::string_view store, const Kernel &kernel) {
  constexpr std::string_view kSendOpen = "fs/fuse/file.c:fuse_send_open";
  auto flags =
      kernel.stores.find({"fuse_open_in.flags", std::string(kSendOpen)});
  if (flags == kernel.stores.end() ||
      flags->second !=
          "`open_flags & ~(O_CREAT | O_EXCL | O_NOCTTY)`; or "
          "&= `~O_TRUNC` when `!fm->fc->atomic_o_trunc`") {
    return false;
  }
  std::vector<std::string_view> whens = absl::StrSplit(store, " when `");
  if (whens.size() != 2) return false;
  std::string_view when = whens[1].substr(0, whens[1].find('`'));
  return !absl::StrContains(when, "||") &&
         absl::c_linear_search(
             std::vector<std::string_view>(absl::StrSplit(when, " && ")),
             "(inarg.flags & O_TRUNC)");
}

// The bits of `field`, or none if a store to it is not of a flag.
std::optional<uint64_t> BitsOf(const std::string &field,
                               const absl::btree_set<std::string> &by,
                               const Kernel &kernel) {
  uint64_t bits = 0;
  for (const std::string &function : by) {
    auto stored = kernel.stores.find({field, function});
    if (stored == kernel.stores.end()) return std::nullopt;
    for (std::string_view store : absl::StrSplit(stored->second, "; or ")) {
      std::optional<uint64_t> more = BitsOfStore(store);
      if (!more.has_value()) return std::nullopt;
      if (field == "fuse_open_in.open_flags" && !kernel.keeps_o_trunc &&
          NeedsOTrunc(store, kernel)) {
        continue;
      }
      bits |= *more;
    }
  }
  return bits;
}

// The words of which each store of `kernel` is of a flag. Not a field of a
// struct in the struct, of which there is no pointer to member.
Words WordsOf(const Kernel &kernel) {
  Words words;
  for (const auto &[field, by] : kernel.fields) {
    std::optional<uint64_t> bits = BitsOf(field, by, kernel);
    if (bits.has_value() && absl::c_count(field, '.') == 1) {
      words[field] = *bits;
    }
  }
  return words;
}

// A comment for each of `bits` that not every kernel sets in `field`: which do.
// `kernels` has the words of each of `tables`.
std::string WhereTheyDiffer(const std::string &field, uint64_t bits,
                            std::span<const ReleaseTable> tables,
                            std::span<const Words> kernels) {
  std::string comments;
  for (int shift = 0; shift < std::numeric_limits<uint64_t>::digits; ++shift) {
    std::vector<std::string> by;
    bool each = true;
    for (size_t i = 0; i < kernels.size(); ++i) {
      if ((kernels[i].at(field) >> shift & 1) == 0) {
        each = false;
        continue;
      }
      absl::c_transform(tables[i].releases, std::back_inserter(by), Name);
    }
    if (each || (bits >> shift & 1) == 0) continue;
    absl::StrAppend(&comments, "// 1 << ", shift, " only by ",
                    absl::StrJoin(by, ", "), ":\n");
  }
  return comments;
}

}  // namespace

absl::StatusOr<std::string> FlagWordsHeader(
    std::span<const ReleaseTable> tables, uint64_t granted) {
  if (tables.empty()) {
    return InvalidArgumentErrorBuilder() << "the table has no kernel";
  }
  std::vector<Words> kernels;
  for (const ReleaseTable &table : tables) {
    ASSIGN_OR_RETURN(Kernel kernel, ReadKernel(table, granted));
    kernels.push_back(WordsOf(kernel));
  }
  Words any = kernels.front();
  for (const Words &words : kernels) {
    absl::erase_if(
        any, [&](const auto &word) { return !words.contains(word.first); });
    for (auto &[field, bits] : any) bits |= words.at(field);
  }
  std::string text = R"(// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Generated by table_header_gen from kernel/extract: do not edit.
#ifndef PROOFS_FLAG_WORDS_H_
#define PROOFS_FLAG_WORDS_H_

#include <linux/fuse.h>

#include <cstdint>

namespace dcfs {

// The bits that any kernel may set in `field`, a pointer to a member of a
// request's struct, after an INIT that fusewire answered. Every bit, where the
// rows do not say.
template <auto field>
inline constexpr uint64_t kBitsOfAnyKernel = ~uint64_t{0};
)";
  for (const auto &[field, bits] : any) {
    absl::StrAppend(&text, WhereTheyDiffer(field, bits, tables, kernels),
                    "template <>\ninline constexpr uint64_t kBitsOfAnyKernel<&",
                    absl::StrReplaceAll(field, {{".", "::"}}), "> = ", bits,
                    ";\n");
  }
  absl::StrAppend(&text, R"(
}  // namespace dcfs

#endif  // PROOFS_FLAG_WORDS_H_
)");
  return text;
}

}  // namespace dcfs
