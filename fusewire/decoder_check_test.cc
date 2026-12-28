// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// fusewire's FUSE request decoders and reply encoders
// (fusewire/fuse_wire.{h,cc}), set against the table the Linux kernel's own
// source gives (kernel/extract/table.txt). The decoders stay hand-written; this
// test is the check that they say what the table says, for every op the table
// has a derived row for.

// WHAT "CHECKED" MEANS. An op checked here agrees with every shape of it, on
// all three pinned kernels: the table has them all, or it is not made. An op is
// checked fully, and need not be listed, when on every pinned kernel that has
// it in its enum the table has a derived row for it. An op checked only against
// some of its rows is also listed in decoder_unchecked.txt as `partly`; an op
// with no row is only listed. The file's reasons must match the rows, or the
// test fails.

// NO SILENT GAPS. Every op the decoder serves (any opcode that is not
// answered ENOSYS) is checked fully or named in decoder_unchecked.txt with
// its reason. A served op in neither fails; so does a listed op that is not
// served or is checked fully, so the file only shrinks.

// THE COMPARISON of what each decoded request holds with what the table's
// shape places, over a finite set of messages, was here; the crux proofs of
// dircachefs's tools/parser_proof replaced it, for every message up to a bound.
// What stays: the rows are comparable, the shapes fusewire does not grant are
// refused, the replies' sizes, and the lists below.

// REQUESTS THAT ARE NONE. RELEASE's object is in the memory an OPEN's reply was
// put in, and whoever drops the last reference to the file sends it. Its rows
// `opcode=0` and `opcode=any[fuse_open_out.open_flags]` are of the object as it
// was made or with that reply in it. The opcode is then 0 or what fusewire's
// own OPEN reply says there. The decoder must answer 0 with ENOSYS, whatever
// follows, and the reply's too, but for FUSE_SETLK where the row says that the
// object is never sent like that (AnObjectSentUnfilledIsNoOpFusewireServes).

// COUNTED ITEMS IN A REPLY (GETXATTR, LISTXATTR, READ, READDIR, READDIRPLUS)
// are the most the reply may hold: the size decoded is that field, and that a
// handler replies no more is not this test's. An `any[text]` item says nothing
// of the reply's size, so READLINK's and an IOCTL's are not checked
// (TheRepliesWhoseSizeIsNotCheckedAreTheseAlone).

// KERNELS AND GUARDS. The rows of every pinned kernel are compared, with one
// shape for each op: two shapes of one op, on one kernel or two, fail the
// test (a size-0 item, `fuse_zero_header`, is nothing on the wire and is
// dropped). A row's `compat=adjusted` stage rewrites a request only below the
// minors the kernel's `compat minor < ...` row lists; fusewire replies
// kFuseProtocolMinor in INIT (fusewire/fuse_wire.h), which must be at or above
// all of them. A row whose guard is `opaque` is a shape the kernel may send.
// `fuse_conn.setxattr_ext` is resolved against every flag
// that a file system can grant (InitFlag), and `fuse_conn.minor < N` against
// the minor it replies: a shape that needs a flag fusewire does not grant, or
// an older minor, is not compared, and the decoder must refuse it. A row with
// another guard fails the test.

// NOTHING SKIPPED. A row with a flag that changes how arguments are copied
// where the row has no such argument (ReadFlags), a reply of a string, a
// line of table.txt of no kind its grammar has, and an op whose parsed derived
// rows are not as many as its op row counts, each fail the test.

// REPLIES. For an op whose derived row gives a reply size, the encoder fusewire
// replies with has exactly that size (a compile-time constant of its return
// type, compared with the row here). An op whose reply is no body (`out=-`)
// is answered with a header alone by fusewire/file_system_server.h, which this
// test does not read. Whether a request waits for a reply at all (`noreply`) is
// what AwaitsReply says of its op.
#include <linux/fuse.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/no_destructor.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "absl/time/time.h"
#include "bedrock/span_of.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "fusewire/decoder_reference.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/served.h"
#include "fusewire/testonly/test_environment.h"
#include "gmock/gmock.h"
#include "gtest/gtest-spi.h"
#include "gtest/gtest.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

using Layout = RowLayout;
using Part = RowPart;
using Shape = RowShape;

// The longest string, in bytes, after the struct part of a message; every
// string of up to this length over {NUL, not NUL} is tried.
constexpr size_t kMaxRegion = 8;
// The first byte of each run of distinct struct bytes.
constexpr std::array<uint8_t, 6> kStarts = {1, 2, 7, 0x40, 0x41, 0x80};
// The bytes a whole struct is also tried filled with: all bits clear, the
// largest positive byte, the sign bit, all bits set.
constexpr std::array<uint8_t, 4> kUniformBytes = {0x00, 0x7f, 0x80, 0xff};
// A name of one byte and its NUL, which ends the messages of a shape with a
// string.
constexpr std::string_view kNameTail("a\0", 2);
// Past every opcode of the pinned kernels' enums, for the search for the
// opcodes the decoder serves.
constexpr uint32_t kProbedOpcodes = 100;
// The words an `op` row of the table starts with: kernel, `op`, value, name.
constexpr size_t kOpValueWord = 2;
constexpr size_t kOpNameWord = 3;
constexpr size_t kOpRowWords = kOpNameWord + 1;
// A message's unique, which no decoder reads.
constexpr uint64_t kUnique = 0x1122334455667788;
constexpr size_t kFewestTaken = 5000;  // requests of the ring
// The bytes past the sum of the struct sizes, twice over, that a message of a
// struct-only shape grows by.
constexpr size_t kGrowth = 16;
// The failures of one op that are reported, so a broken decoder does not
// print thousands.
constexpr size_t kMaxReported = 5;
// Later than every release.
constexpr Release kNoRelease = {.version = std::numeric_limits<int>::max()};

// ---- The table, read by this file's own few lines ----

// Each distinct table of the file (kernel/extract/releases.h) is one kernel
// here, named by the first release that has it.

// A shape the table gives an op.
struct DerivedRow {
  std::string kernel;
  Shape in;
  size_t out_bytes = 0;  // of all the reply's structs; 0 for `-`
  // The reply's payload: the most it may hold is a field of the request.
  std::optional<RowItem> out_payload = std::nullopt;
  bool out_exact = false;   // the payload must be as long as it may be
  bool out_short = false;   // the reply's struct may be cut short
  bool out_unsaid = false;  // the row does not say the reply's size
  bool noreply = false;     // nobody waits for a reply
  // Sent only to a daemon whose INIT reply has an older minor than fusewire's.
  bool older_minor = false;
  // The payload that a field of the first struct counts, which is 0: the row
  // has no item for it.
  std::optional<RowItem> no_bytes = std::nullopt;
  // The INIT flags without one of which the kernel does not send this shape;
  // 0 when it may always. `without` is the same of a shape sent only where a
  // flag is not granted.
  uint64_t needs = 0;
  uint64_t without = 0;
};

struct Op {
  uint32_t value = 0;
  // The kernels that have it, and how many derived rows each has.
  absl::btree_map<std::string, int> kernels;
  std::vector<DerivedRow> rows;
};

// A row of an object sent before a request was made of it.
struct UnfilledRow {
  std::string kernel;
  std::string opcode;   // `0[never stored]` or `any[STRUCT.FIELD]`
  bool unsent = false;  // the table derives that it is always filled by then
};

struct Table {
  absl::btree_map<std::string, Op> ops;  // by name, without `FUSE_`
  std::vector<UnfilledRow> unfilled;
  absl::btree_map<std::string, uint32_t> largest_compat;  // by kernel
  absl::btree_set<std::string> kernels;                   // of the op rows
};

std::string Read(std::string_view variable) {
  absl::StatusOr<std::string> text =
      ReadFileToString(RequiredVariable(variable));
  EXPECT_THAT(text, absl_testing::IsOk());
  return text.ok() ? *std::move(text) : "";
}

std::string_view FieldOf(const std::vector<std::string_view> &fields,
                         std::string_view name) {
  for (std::string_view field : fields) {
    if (absl::ConsumePrefix(&field, name)) {
      return field;
    }
  }
  return "";
}

int CountOf(const std::vector<std::string_view> &words, std::string_view name) {
  for (std::string_view word : words) {
    int count = 0;
    if (absl::ConsumePrefix(&word, name) && absl::SimpleAtoi(word, &count)) {
      return count;
    }
  }
  ADD_FAILURE() << "no " << name << " in an op row";
  return 0;
}

std::string NameOfOp(std::string_view text) {
  std::string_view name = text.substr(0, text.find(']'));
  name.remove_prefix(name.find('[') + 1);
  absl::ConsumePrefix(&name, "FUSE_");
  return std::string(name);
}

size_t StructBytes(const Shape &shape) {
  size_t bytes = 0;
  for (const RowItem &item : shape.items) {
    bytes += item.kind == RowItemKind::kStruct ? item.size : 0;
  }
  return bytes;
}

const RowItem *ItemOf(const Shape &shape, RowItemKind kind) {
  auto found = std::ranges::find(shape.items, kind, &RowItem::kind);
  return found == shape.items.end() ? nullptr : &*found;
}

bool HasString(const Shape &shape) {
  return ItemOf(shape, RowItemKind::kString) != nullptr;
}

// Whether no request has the page flag `flag` that a row of a send in
// `function` of the op `op` says is set. The rows of fuse_direct_io
// (fuse_do_direct_io from v7.4 on) have such: fuse_get_user_pages, which it
// calls, sets in_pages for a write and out_pages for a read, and it tests the
// same `write`, which nothing changes, again to send the one or the other
// (fs/fuse/file.c, Linux v6.12, v6.18, v7.3-rc7 and v7.4). The extractor does
// not relate the two tests, so it has a row for each pair.

// Nor has an IOCTL fusewire is sent in_pages without a payload: fuse_do_ioctl
// leaves the flag set only when it sends one again, for a reply that asked it
// to and gave another list, with no bytes to copy in (fs/fuse/ioctl.c, the same
// kernels), and no reply of fusewire's asks it to (NoIoctlIsAskedForAgain).
bool IsOfNoRequest(std::string_view function, std::string_view op,
                   std::string_view flag) {
  if (op == "IOCTL" && flag == "in_pages") {
    return function == "fs/fuse/ioctl.c:fuse_do_ioctl";
  }
  return (function == "fs/fuse/file.c:fuse_direct_io" ||
          function == "fs/fuse/file.c:fuse_do_direct_io") &&
         ((op == "READ" && flag == "in_pages") ||
          (op == "WRITE" && flag == "out_pages"));
}

// The flags of a row that change how its arguments are copied. `out_argvar` and
// `is_ext` say what the row's items do. The others put the last argument's
// bytes in the kernel's pages, and say what becomes of them there (fs/fuse/
// dev.c, fuse_copy_args and fuse_copy_folios, Linux v6.12, v6.18 and v7.3-rc7):
// the wire has the same bytes, as many as the size says, so they may be set
// where there are such bytes and nowhere else, whatever the guard, but in a row
// known to be of no request (IsOfNoRequest). `noreply` and `ext_idx` do not
// change what is on the wire.
void ReadFlags(std::string_view flags, std::string_view function,
               std::string_view op, std::string_view line, DerivedRow &row) {
  bool extended = ItemOf(row.in, RowItemKind::kExtension) != nullptr;
  bool data_in = ItemOf(row.in, RowItemKind::kPayload) != nullptr;
  bool data_out = row.out_payload.has_value() || row.out_unsaid;
  for (std::string_view flag : absl::StrSplit(flags, ',')) {
    std::vector<std::string_view> parts = absl::StrSplit(flag, ':');
    ASSERT_EQ(parts.size(), 2u) << line;
    if (parts[0] == "out_argvar") {
      EXPECT_TRUE(data_out || row.out_bytes > 0 || parts[1] == "0") << line;
      row.out_short = !data_out && parts[1] == "1";
      row.out_exact = row.out_payload.has_value() && parts[1] == "0";
    } else if (parts[0] == "is_ext") {
      EXPECT_EQ(parts[1], extended ? "1" : "0") << line;
    } else if (parts[0] == "noreply") {
      row.noreply = parts[1] == "1";
    } else if (parts[0] != "ext_idx") {
      bool data = parts[0] == "in_pages" ? data_in : data_out;
      EXPECT_TRUE(
          parts[1] == "0" ||
          (parts[1] == "1" && (data || IsOfNoRequest(function, op, parts[0]))))
          << "a flag of bytes the row does not have (" << flag << "): " << line;
    }
  }
}

// What the guard of a row says of the INIT flags: `fuse_conn.setxattr_ext` is
// set by process_init_reply for FUSE_SETXATTR_EXT alone (fs/fuse/inode.c, Linux
// v6.12, v6.18 and v7.3-rc7). Of the minor: process_init_reply sets
// `fuse_conn.minor` to the one the daemon replies, kFuseProtocolMinor, before
// any request but INIT is sent (the same function). `fuse_conn.sync_init`, set
// for a daemon that asked to be sent INIT while mount(2) waits (v6.18's
// FUSE_DEV_IOC_SYNC_INIT), says who waits for INIT, not what it is, and
// `fuse_conn.async_read` the same of a READ ahead. `!(arg0.STRUCT.FIELD)` says
// that a field of the request is 0: of a payload it counts there is none. An
// opaque literal says nothing; any other fails.
void ReadGuard(std::string_view guard, std::string_view line, DerivedRow &row) {
  for (std::string_view literal : absl::StrSplit(guard, " && ")) {
    std::string_view minor = literal;
    bool negated = absl::ConsumePrefix(&minor, "!(");
    uint32_t bound = 0;
    if (literal == "fuse_conn.setxattr_ext") {
      row.needs |= FUSE_SETXATTR_EXT;
    } else if (literal == "!(fuse_conn.setxattr_ext)") {
      row.without |= FUSE_SETXATTR_EXT;
    } else if (absl::ConsumePrefix(&minor, "fuse_conn.minor < ") &&
               (!negated || absl::ConsumeSuffix(&minor, ")")) &&
               absl::SimpleAtoi(minor, &bound)) {
      row.older_minor =
          row.older_minor || (kFuseProtocolMinor < bound) == negated;
    } else if (absl::StartsWith(literal, "!(arg0.")) {
      std::string_view field = literal;
      absl::ConsumePrefix(&field, "!(arg0.");
      absl::ConsumeSuffix(&field, ")");
      ASSERT_FALSE(row.in.items.empty()) << line;
      row.no_bytes = PayloadCountedBy(field, row.in.items.front());
      EXPECT_TRUE(row.no_bytes.has_value()) << line;
    } else if (literal != "-" && literal != "fuse_conn.sync_init" &&
               literal != "!(fuse_conn.sync_init)" &&
               literal != "fuse_conn.async_read" &&
               literal != "!(fuse_conn.async_read)") {
      EXPECT_EQ(literal, "opaque")
          << "a guard this test does not resolve: " << line;
    }
  }
}

// The row of a derived row's text (`in=`, `out=`, `flags=`, `guard=` and
// `op=` fields), with the op's name.
std::pair<std::string, DerivedRow> ShapeRow(
    const std::vector<std::string_view> &fields, std::string_view kernel,
    std::string_view line) {
  absl::StatusOr<Shape> in = ParseRowShape(FieldOf(fields, "in="));
  EXPECT_THAT(in, absl_testing::IsOk()) << line;
  DerivedRow row = {.kernel = std::string(kernel), .in = in.value_or(Shape{})};
  absl::StatusOr<Shape> out = ParseReplyShape(FieldOf(fields, "out="), row.in);
  EXPECT_THAT(out, absl_testing::IsOk()) << line;
  Shape reply = out.value_or(Shape{});
  EXPECT_FALSE(HasString(reply)) << "a string reply: " << line;
  row.out_bytes = StructBytes(reply);
  if (const RowItem *payload = ItemOf(reply, RowItemKind::kPayload)) {
    EXPECT_EQ(*payload, reply.items.back()) << "more after it: " << line;
    row.out_payload = *payload;
  }
  row.out_unsaid = ItemOf(reply, RowItemKind::kUnsaid) != nullptr;
  ReadGuard(FieldOf(fields, "guard="), line, row);
  if (ItemOf(row.in, RowItemKind::kExtension) != nullptr) {
    // get_create_ext makes an extension for fc->init_security or
    // fc->create_supp_group alone, each set by process_init_reply for its flag
    // (fs/fuse/dir.c and inode.c, Linux v6.12, v6.18 and v7.3-rc7); the row's
    // guard is on the size it computed, which is opaque.
    row.needs |= FUSE_SECURITY_CTX | FUSE_CREATE_SUPP_GROUP;
  }
  // `KERNEL FILE:FUNC#N derived`
  std::string_view function = fields[0].substr(0, fields[0].find('#'));
  function.remove_prefix(kernel.size() + 1);
  std::string op = NameOfOp(FieldOf(fields, "op="));
  ReadFlags(FieldOf(fields, "flags="), function, op, line, row);
  return {std::move(op), std::move(row)};
}

// The kinds of line table.txt has besides its comments (its header's
// grammar), by what each says.
enum class LineKind { kOp, kDerived, kUnfilled, kCompat, kOther, kUnknown };

LineKind KindOfLine(std::string_view line,
                    const std::vector<std::string_view> &fields,
                    const std::vector<std::string_view> &words) {
  if (words.size() >= kOpRowWords && words[1] == "op") {
    return LineKind::kOp;
  }
  if (fields[0].ends_with(" derived")) {
    return FieldOf(fields, "opcode=").empty() ? LineKind::kDerived
                                              : LineKind::kUnfilled;
  }
  if (absl::StrContains(line, " compat minor < ")) {
    return LineKind::kCompat;
  }
  for (std::string_view known :
       {" consumer modelled: ", " consumer copies nothing", " header ",
        " compat unconditional", " copy#", " copy: ", " reply#", " rule ",
        " counted ", " ring fs/", " whole fs/", " read fs/", " awaits fs/",
        " interrupts fs/", " value ", " lookup fs/", " forget fs/", " open fs/",
        " release fs/", " enosys ", " init ", " locks fs/"}) {
    if (absl::StrContains(line, known)) {
      return LineKind::kOther;
    }
  }
  return LineKind::kUnknown;
}

Table ReadTable(std::string_view text) {
  Table table;
  std::vector<std::pair<std::string, DerivedRow>> derived;
  for (std::string_view line : absl::StrSplit(text, '\n', absl::SkipEmpty())) {
    if (line.starts_with('#')) {
      continue;
    }
    std::vector<std::string_view> fields = absl::StrSplit(line, " | ");
    std::vector<std::string_view> words =
        absl::StrSplit(fields[0], ' ', absl::SkipEmpty());
    LineKind kind = KindOfLine(line, fields, words);
    EXPECT_NE(kind, LineKind::kUnknown)
        << "a line of no kind the table's grammar has: " << line;
    if (kind == LineKind::kOp) {
      // KERNEL op VALUE NAME | derived=D
      Op &op =
          table
              .ops[std::string(absl::StripPrefix(words[kOpNameWord], "FUSE_"))];
      EXPECT_TRUE(absl::SimpleAtoi(words[kOpValueWord], &op.value));
      std::vector<std::string_view> counts =
          absl::StrSplit(fields[1], ' ', absl::SkipEmpty());
      op.kernels[std::string(words[0])] = CountOf(counts, "derived=");
      table.kernels.emplace(words[0]);
    } else if (kind == LineKind::kCompat) {
      std::string_view minors = line.substr(line.find('<'));
      absl::ConsumePrefix(&minors, "< ");
      uint32_t largest = 0;
      for (std::string_view minor : absl::StrSplit(minors, ';')) {
        uint32_t value = 0;
        EXPECT_TRUE(absl::SimpleAtoi(minor, &value)) << line;
        largest = std::max(largest, value);
      }
      table.largest_compat[std::string(words[0])] = largest;
    } else if (kind == LineKind::kDerived) {
      derived.push_back(ShapeRow(fields, words[0], line));
    } else if (kind == LineKind::kUnfilled) {
      table.unfilled.push_back(
          {.kernel = std::string(words[0]),
           .opcode = std::string(FieldOf(fields, "opcode=")),
           .unsent = !FieldOf(fields, "unsent=").empty()});
    }
  }
  for (auto &[name, row] : derived) {
    table.ops[name].rows.push_back(std::move(row));
  }
  return table;
}

std::string TableText() {
  absl::StatusOr<std::string> rows = RowsOfEachTable(Read("TABLE"));
  EXPECT_THAT(rows, absl_testing::IsOk());
  return rows.ok() ? *std::move(rows) : "";
}

Table LoadTable() { return ReadTable(TableText()); }

// The derived rows this test parsed of each op on each kernel are as many as
// the op rows count, so no row of the table went unread.
void ExpectEveryDerivedRowRead(const Table &table) {
  for (const auto &[name, op] : table.ops) {
    absl::btree_map<std::string, int> parsed;
    for (const DerivedRow &row : op.rows) {
      ++parsed[row.kernel];
    }
    for (const auto &[kernel, count] : op.kernels) {
      EXPECT_EQ(parsed[kernel], count) << name << " on " << kernel;
      parsed.erase(kernel);
    }
    for (const auto &[kernel, count] : parsed) {
      EXPECT_EQ(count, 0) << name << " has rows on " << kernel << ", which "
                          << "has no op row for it";
    }
  }
}

// ---- What fusewire serves ----

absl::StatusOr<DecodedRequest> Decode(uint32_t opcode, std::string_view args,
                                      std::vector<char> &storage) {
  fuse_in_header header = {};
  header.len = static_cast<uint32_t>(sizeof(header) + args.size());
  header.opcode = opcode;
  header.unique = kUnique;
  storage.assign(sizeof(header) + args.size(), '\0');
  Store(std::span<char>(storage), header);
  std::ranges::copy(args, storage.begin() + sizeof(header));
  return DecodeDeviceMessage(storage, opcode == FUSE_INIT
                                          ? SessionState::kAwaitingInit
                                          : SessionState::kInitialized);
}

bool Accepts(uint32_t opcode, std::string_view args) {
  std::vector<char> storage;
  return Decode(opcode, args, storage).ok();
}

// Whether the ring's decoder takes a request whose opcode header is `op`, with
// an older request's bytes behind it.
bool RingAccepts(uint32_t opcode, std::string_view op,
                 std::string_view payload) {
  fuse_in_header header = {};
  header.len =
      static_cast<uint32_t>(sizeof(header) + op.size() + payload.size());
  header.opcode = opcode;
  header.unique = kUnique;
  std::array<char, sizeof(header)> bytes = {};
  Store(std::span<char>(bytes), header);
  std::array<char, sizeof(fuse_uring_req_header::op_in)> op_in = {};
  op_in.fill('\x5a');
  std::ranges::copy(op, op_in.begin());
  // Of exactly its size, so that a sanitizer sees a read past it.
  std::vector<char> data(payload.begin(), payload.end());
  return DecodeRingRequest(bytes, op_in, data).ok();
}

// The size a request decoded from `args` gives a handler for its reply, for the
// requests that ask for up to so many bytes; nothing when the message is
// refused or is another request.
std::optional<size_t> RoomDecoded(uint32_t opcode, std::string_view args) {
  std::vector<char> storage;
  absl::StatusOr<DecodedRequest> decoded = Decode(opcode, args, storage);
  RequestBody body =
      decoded.ok() ? decoded->body : RequestBody(UnsupportedRequest{});
  return std::visit(
      [](const auto &request) -> std::optional<size_t> {
        using Request = std::decay_t<decltype(request)>;
        if constexpr (std::is_same_v<Request, GetxattrRequest> ||
                      std::is_same_v<Request, ListxattrRequest> ||
                      std::is_same_v<Request, ReadRequest> ||
                      std::is_same_v<Request, ReaddirRequest> ||
                      std::is_same_v<Request, ReaddirplusRequest>) {
          return request.size;
        }
        if constexpr (std::is_same_v<Request, FuseIoctlRequest>) {
          return request.out_size;
        }
        return std::nullopt;
      },
      body);
}

// The names of the opcodes the decoder serves, by the table's names (an
// opcode no row names is `OP<N>`).
absl::btree_map<std::string, uint32_t> ServedOps(const Table &table) {
  absl::btree_map<uint32_t, std::string> names;
  absl::btree_set<uint32_t> probed;
  for (uint32_t opcode = 0; opcode <= kProbedOpcodes; ++opcode) {
    probed.insert(opcode);
  }
  for (const auto &[name, op] : table.ops) {
    names[op.value] = name;
    probed.insert(op.value);
  }
  absl::btree_map<std::string, uint32_t> served;
  for (uint32_t opcode : probed) {
    if (Serves(opcode)) {
      served[names.contains(opcode) ? names[opcode]
                                    : absl::StrCat("OP", opcode)] = opcode;
    }
  }
  return served;
}

// An op checked on every kernel that has it, by what the table counts.
bool CheckedFully(const Op &op) {
  return std::ranges::all_of(
      op.kernels, [](const auto &kernel) { return kernel.second > 0; });
}

// The ops decoder_unchecked.txt lists, by name, with their reasons.
absl::btree_map<std::string, std::string> ReadUnchecked() {
  absl::btree_map<std::string, std::string> listed;
  for (std::string_view line :
       absl::StrSplit(Read("UNCHECKED"), '\n', absl::SkipEmpty())) {
    if (line.starts_with('#')) {
      continue;
    }
    size_t bar = line.find(" | ");
    EXPECT_NE(bar, std::string_view::npos) << "not `OP | reason`: " << line;
    if (bar == std::string_view::npos) {
      continue;
    }
    EXPECT_TRUE(
        listed.emplace(line.substr(0, bar), line.substr(bar + 3)).second)
        << "listed twice: " << line;
    EXPECT_GT(line.size(), bar + 3) << "no reason: " << line;
  }
  return listed;
}

// The UAPI struct at `part`, the rest of it zero when the part is its start
// (the 8 bytes of a fuse_setxattr_in).
template <typename T>
T Load(std::string_view args, const Part &part) {
  std::array<char, sizeof(T)> raw = {};
  std::ranges::copy(args.substr(part.offset, std::min(sizeof(T), part.size)),
                    raw.begin());
  return std::bit_cast<T>(raw);
}

// A field of a struct set to each of `values`, in messages that otherwise
// hold distinct bytes: the values a decoder computes with (a flag word, a
// clamp, a sign) take effect only at the values that matter.
struct ValueCase {
  size_t offset;
  size_t width;  // 4 or 8 bytes
  std::vector<uint64_t> values;
};

ValueCase Field(size_t offset, size_t width, std::vector<uint64_t> values) {
  return {.offset = offset, .width = width, .values = std::move(values)};
}

// The values of a 64-bit offset: small, the sign bit and what is below it,
// and all ones (-1).
std::vector<uint64_t> OffsetValues() {
  constexpr uint64_t kSign = uint64_t{1} << 63;
  return {0, 1, kSign - 1, kSign, std::numeric_limits<uint64_t>::max()};
}

// The size a request asks for in its reply: 0, which is a (LIST|GET)XATTR's
// query of the size the value needs, then one byte, a page-sized buffer's worth
// more, and the largest.
std::vector<uint64_t> RoomValues() {
  constexpr uint64_t kLargeBuffer = 65536;
  return {0, 1, kLargeBuffer, std::numeric_limits<uint32_t>::max()};
}

// The struct fields of an op whose values matter to a decision of the decoder
// (an offset's sign, a flag word, a size), which the messages of the replies'
// room test vary.
struct Expectation {
  std::vector<ValueCase> values = {};
};

Expectation ReadExpectation() {
  return {.values = {Field(offsetof(fuse_read_in, offset),
                           sizeof(fuse_read_in::offset), OffsetValues()),
                     Field(offsetof(fuse_read_in, size),
                           sizeof(fuse_read_in::size), RoomValues())}};
}

const absl::btree_map<std::string, Expectation> &Expectations() {
  static const absl::NoDestructor<absl::btree_map<std::string, Expectation>>
      kExpectations(absl::btree_map<std::string, Expectation>{
          {"IOCTL",
           {.values = {Field(offsetof(fuse_ioctl_in, out_size),
                             sizeof(fuse_ioctl_in::out_size), RoomValues())}}},
          {"GETXATTR",
           {.values = {Field(offsetof(fuse_getxattr_in, size),
                             sizeof(fuse_getxattr_in::size), RoomValues())}}},
          {"LISTXATTR",
           {.values = {Field(offsetof(fuse_getxattr_in, size),
                             sizeof(fuse_getxattr_in::size), RoomValues())}}},
          {"READ", ReadExpectation()},
          {"READDIR", ReadExpectation()},
          {"READDIRPLUS", ReadExpectation()},
      });
  return *kExpectations;
}

// The values to vary in the messages of `op`'s counted reply, if it has any.
const std::vector<ValueCase> &ValuesOf(const std::string &op) {
  static const absl::NoDestructor<std::vector<ValueCase>> kNone;
  auto found = Expectations().find(op);
  return found == Expectations().end() ? *kNone : found->second.values;
}

// ---- The messages ----

// `size` distinct bytes: start, start + 1, ...
std::string Distinct(uint8_t start, size_t size) {
  std::string bytes(size, '\0');
  for (size_t i = 0; i < size; ++i) {
    bytes[i] = static_cast<char>(start + i);
  }
  return bytes;
}

// A string of `length` bytes with a NUL where `nuls` has a bit set, and the
// letters a, b, ... elsewhere.
std::string Region(size_t length, uint32_t nuls) {
  std::string region(length, '\0');
  for (size_t i = 0; i < length; ++i) {
    bool nul = ((nuls >> i) % 2) != 0;
    region[i] = nul ? '\0' : static_cast<char>('a' + i);
  }
  return region;
}

// Whether the shape's structs all come before its strings and a payload last,
// the order the messages are made in and RowItemKind names the kinds in.
bool StructsThenStrings(const Shape &shape) {
  return std::ranges::is_sorted(shape.items, {}, &RowItem::kind);
}

// The messages of a shape with no string: every length up to twice its
// struct bytes and kGrowth more.
void AddStructMessages(uint8_t start, size_t fixed,
                       std::vector<std::string> &messages) {
  for (size_t size = 0; size <= (2 * fixed) + kGrowth; ++size) {
    messages.push_back(Distinct(start, size));
  }
}

// The messages of a shape with a string: every shorter than its struct
// bytes, and the whole struct bytes with every string up to kMaxRegion.
void AddStringMessages(uint8_t start, size_t fixed,
                       std::vector<std::string> &messages) {
  for (size_t size = 0; size < fixed; ++size) {
    messages.push_back(Distinct(start, size));
  }
  for (size_t length = 0; length <= kMaxRegion; ++length) {
    for (uint32_t nuls = 0; nuls < (uint32_t{1} << length); ++nuls) {
      messages.push_back(Distinct(start, fixed) + Region(length, nuls));
    }
  }
}

// The messages of a shape whose payload `count_at` bytes into its structs
// counts: every string of up to kMaxRegion bytes over {NUL, not NUL} after the
// structs, for every count up to one more than that, so that each place the
// name may end meets a payload one short, exact and one over; the counts an
// addition to a 32-bit or a signed size would wrap at; and payloads longer than
// one read of a page, with their count off by one each way.
void AddCountedMessages(size_t fixed, size_t count_at,
                        std::vector<std::string> &messages) {
  constexpr uint32_t kMax = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kSign = uint32_t{1} << 31;
  constexpr uint32_t kLong = 65536;
  std::vector<uint32_t> counts = {kSign - 1, kSign, kSign + 1};
  for (uint32_t near = 0; near <= kMaxRegion + 1; ++near) {
    counts.push_back(near);
    counts.push_back(kMax - near);
    counts.push_back(kMax - static_cast<uint32_t>(fixed) - near);
  }
  auto counted = [&](uint8_t start, uint32_t count, std::string_view rest) {
    std::string message = Distinct(start, fixed);
    Store(std::span<char>(message).subspan(count_at), count);
    messages.push_back(absl::StrCat(message, rest));
  };
  for (uint32_t count : counts) {
    for (size_t length = 0; length <= kMaxRegion; ++length) {
      for (uint32_t nuls = 0; nuls < (uint32_t{1} << length); ++nuls) {
        counted(kStarts[0], count, Region(length, nuls));
      }
    }
  }
  for (uint8_t start : kStarts) {
    std::string rest = absl::StrCat(kNameTail, std::string(kLong, 'v'));
    for (uint32_t count : {kLong - 1, kLong, kLong + 1}) {
      counted(start, count, rest);
    }
  }
}

// The messages of a shape whose payload is structs of `each` bytes, which the
// 32 bits `count_at` count: lists of a few, whole, a byte short and a byte
// over, with the counts around theirs, and with those that are the same, or one
// more, when the product is taken in 32 bits.
void AddListMessages(size_t fixed, size_t count_at, size_t each,
                     std::vector<std::string> &messages) {
  constexpr uint32_t kMost = 3;
  constexpr uint64_t kWords = uint64_t{1} << 32;
  for (uint32_t structs = 0; structs <= kMost; ++structs) {
    std::vector<uint32_t> counts = {structs, structs + 1,
                                    std::numeric_limits<uint32_t>::max()};
    if (structs > 0) {
      counts.push_back(structs - 1);
    }
    for (uint64_t wraps = kWords / each; wraps < kWords; wraps *= 2) {
      counts.push_back(static_cast<uint32_t>(wraps) + structs);
    }
    for (uint32_t count : counts) {
      std::string message = Distinct(kStarts[0], fixed);
      Store(std::span<char>(message).subspan(count_at), count);
      std::string list = Distinct(kStarts[1], structs * each);
      messages.push_back(absl::StrCat(message, list));
      messages.push_back(absl::StrCat(message, list, "x"));
      if (!list.empty()) {
        list.pop_back();
        messages.push_back(absl::StrCat(message, list));
      }
    }
  }
}

// The struct bytes of a message, distinct, with `field` set to `value`.
std::string WithValue(size_t fixed, const ValueCase &field, uint64_t value) {
  std::string bytes = Distinct(kStarts[0], fixed);
  if (field.width == sizeof(uint32_t)) {
    Store(std::span<char>(bytes).subspan(field.offset),
          static_cast<uint32_t>(value));
  } else {
    Store(std::span<char>(bytes).subspan(field.offset), value);
  }
  return bytes;
}

// The messages that set one field to each of its values, and those whose
// struct bytes are all alike (every bit clear, or set, or only the sign).
// Each is followed by `names`, which make a message of a shape with strings
// valid, and by a payload, which `payload` counts, in a shape with one.
void AddValueMessages(size_t fixed, const std::vector<ValueCase> &cases,
                      std::string_view names, const RowItem *payload,
                      std::vector<std::string> &messages) {
  constexpr uint32_t kCounted = 4;
  auto add = [&](std::string bytes) {
    std::string data;
    if (payload != nullptr) {
      uint32_t count = kCounted;
      data = Distinct(kStarts[0], count * payload->size);
      Store(std::span<char>(bytes).subspan(payload->count_at), count);
    }
    messages.push_back(absl::StrCat(bytes, names, data));
  };
  for (const ValueCase &field : cases) {
    for (uint64_t value : field.values) {
      add(WithValue(fixed, field, value));
    }
  }
  for (uint8_t byte : kUniformBytes) {
    add(std::string(fixed, static_cast<char>(byte)));
  }
}

// The arguments of every message of the set the header describes, for
// `shape` and the fields of it whose values matter.
std::vector<std::string> Messages(const Shape &shape,
                                  const std::vector<ValueCase> &cases = {}) {
  EXPECT_TRUE(StructsThenStrings(shape)) << "a struct after a string or both "
                                         << "after a payload";
  const RowItem *payload = ItemOf(shape, RowItemKind::kPayload);
  std::vector<std::string> messages;
  for (uint8_t start : kStarts) {
    if (HasString(shape)) {
      AddStringMessages(start, StructBytes(shape), messages);
    } else {
      AddStructMessages(start, StructBytes(shape), messages);
    }
  }
  if (StructBytes(shape) > 0) {
    std::string names;
    for (const RowItem &item : shape.items) {
      absl::StrAppend(&names, item.kind == RowItemKind::kString
                                  ? kNameTail
                                  : std::string_view());
    }
    AddValueMessages(StructBytes(shape), cases, names, payload, messages);
  }
  if (payload != nullptr && payload->size == 1) {
    AddCountedMessages(StructBytes(shape), payload->count_at, messages);
  } else if (payload != nullptr) {
    AddListMessages(StructBytes(shape), payload->count_at, payload->size,
                    messages);
  }
  return messages;
}

std::string Hex(std::string_view bytes) {
  std::string text;
  for (char byte : bytes) {
    absl::StrAppend(&text,
                    absl::Hex(static_cast<uint8_t>(byte), absl::kZeroPad2));
  }
  return text;
}

// Whether a kernel may send fusewire this shape, by what fusewire grants.
bool SentToFusewire(const DerivedRow &row) {
  static const uint64_t kGranted = GrantedFlags();
  EXPECT_EQ(row.without & kGranted, 0u)
      << "fusewire grants a flag that ends the shape it decodes";
  return !row.older_minor && (row.needs == 0 || (row.needs & kGranted) != 0);
}

// The shape of `row`, with the payload of no bytes that its guard says it has.
Shape WithNoBytes(const DerivedRow &row, const RowItem &no_bytes) {
  Shape shape = row.in;
  shape.items.push_back(no_bytes);
  return shape;
}

// The one shape the derived rows of `name` that fusewire may be sent give on
// all the kernels: that of a row that has it with no bytes in its payload is
// the same.
Shape ShapeOf(const std::string &name, const Op &op) {
  Shape shape;
  bool sent = false;
  for (const DerivedRow &row : op.rows) {
    if (SentToFusewire(row) &&
        (!sent || row.in.items.size() > shape.items.size())) {
      shape = row.in;
      sent = true;
    }
  }
  for (const DerivedRow &row : op.rows) {
    if (!SentToFusewire(row) || (row.no_bytes.has_value() &&
                                 WithNoBytes(row, *row.no_bytes) == shape)) {
      continue;
    }
    EXPECT_EQ(row.in, shape)
        << name << ": the rows give two shapes (" << row.kernel
        << " differs): this test compares one";
  }
  EXPECT_TRUE(sent) << name << ": no row fusewire may be sent";
  return shape;
}

TEST(DecoderCheckTest, TheDerivedRowsOfEveryKernelAreComparable) {
  Table table = LoadTable();
  ASSERT_FALSE(table.ops.empty());
  ExpectEveryDerivedRowRead(table);
  EXPECT_THAT(table.kernels, testing::Not(testing::IsEmpty()));
  for (const std::string &kernel : table.kernels) {
    ASSERT_TRUE(table.largest_compat.contains(kernel))
        << kernel << ": no `compat minor < ...` row, so its compat stage may "
        << "rewrite a request at any minor";
    EXPECT_LE(table.largest_compat.at(kernel), kFuseProtocolMinor) << kernel;
  }
}

// The ring has the struct of a request apart from what follows it. Its decoder
// takes the messages that the device's takes, and the opcode header's length
// must be the struct's, which only `len` says. The proofs say this of every
// message up to a length; these are longer, and run with the sanitizers.
TEST(DecoderCheckTest, TheRingsDecoderTakesWhatTheDevicesDoes) {
  Table table = LoadTable();
  size_t taken = 0;
  for (const auto &[name, opcode] : ServedOps(table)) {
    auto op = table.ops.find(name);
    if (op == table.ops.end() || op->second.rows.empty() ||
        opcode == FUSE_INIT) {
      continue;
    }
    Shape shape = ShapeOf(name, op->second);
    size_t fixed = StructBytes(shape);
    for (const std::string &args : Messages(shape, ValuesOf(name))) {
      if (args.size() < fixed) continue;
      std::string_view payload = std::string_view(args).substr(fixed);
      EXPECT_EQ(RingAccepts(opcode, args.substr(0, fixed), payload),
                Accepts(opcode, args))
          << name << " of " << Hex(args);
      if (fixed > 0) {
        EXPECT_FALSE(RingAccepts(opcode, args.substr(0, fixed - 1), payload))
            << name << " with a struct a byte short";
      }
      taken += Accepts(opcode, args) ? 1 : 0;
    }
  }
  EXPECT_GT(taken, kFewestTaken);
}

// A page flag of a row that has no such bytes is refused, whatever the row's
// guard and function, but for the two that fuse_direct_io's rows have of no
// request; and the table does have those, so the exemption is needed.
TEST(DecoderCheckTest, APageFlagWithoutItsBytesIsRefused) {
  auto row = [](std::string_view function, std::string_view op,
                std::string_view flag) {
    bool read = op == "15[FUSE_READ]";
    return absl::StrCat(
        "6.18.68 fs/fuse/", function, "#1 derived | via=v | op=", op, " | in=",
        read ? "40[sizeof(ia->read.in)]"
             : "40[sizeof(ia->write.in)];bytes[len == arg0.fuse_write_in.size]",
        " | out=",
        read ? "bytes[len == arg0.fuse_read_in.size]"
             : "8[sizeof(ia->write.out)]",
        " | flags=", flag, " | compat=none | guard=opaque");
  };
  constexpr std::string_view kRead = "15[FUSE_READ]";
  constexpr std::string_view kWrite = "16[FUSE_WRITE]";
  constexpr std::string_view kDirect = "file.c:fuse_direct_io";
  constexpr std::string_view kRefusal = "a flag of bytes the row does not have";
  for (const std::string &refused :
       {row("file.c:fuse_perform_write", kWrite, "out_pages:1"),
        row("file.c:fuse_do_readfolio", kRead, "in_pages:1"),
        row("dir.c:fuse_direct_io", kRead, "in_pages:1"),
        row(kDirect, kWrite, "page_zeroing:1"),
        row(kDirect, kWrite, "page_replace:1")}) {
    EXPECT_NONFATAL_FAILURE(ReadTable(refused), std::string(kRefusal));
  }
  for (const std::string &taken :
       {row(kDirect, kRead, "in_pages:1"), row(kDirect, kWrite, "out_pages:1"),
        row("file.c:fuse_do_direct_io", kRead, "in_pages:1"),
        row("file.c:fuse_do_readfolio", kRead, "out_pages:1"),
        row("file.c:fuse_perform_write", kWrite, "in_pages:1")}) {
    ReadTable(taken);
  }
  std::string table = TableText();
  EXPECT_THAT(table, testing::ContainsRegex(
                         "fuse_direct_io#.*FUSE_READ.*flags=in_pages:1"));
  EXPECT_THAT(table,
              testing::ContainsRegex(
                  "fuse_direct_io#.*FUSE_WRITE.*flags=in_pages:0,out_pages:1"));
}

// The kernels an op's rows are from.
absl::btree_set<std::string> RowKernels(const Op &op) {
  absl::btree_set<std::string> kernels;
  for (const DerivedRow &row : op.rows) {
    kernels.insert(row.kernel);
  }
  return kernels;
}

// The kernels a `partly: kernels=A,B; ...` reason says the op is compared on.
absl::btree_set<std::string> NamedKernels(std::string_view reason) {
  absl::ConsumePrefix(&reason, "partly: kernels=");
  absl::btree_set<std::string> kernels =
      absl::StrSplit(reason.substr(0, reason.find(';')), ',');
  return kernels;
}

// A listed reason says what the table says of the op: `partly` for an op with
// rows, on the kernels the line names; `no derived row` for one with none.
void ExpectReasonMatchesTable(const std::string &name, std::string_view reason,
                              const Table &table) {
  Op none;
  auto found = table.ops.find(name);
  const Op &op = found != table.ops.end() ? found->second : none;
  bool partly = absl::StartsWith(reason, "partly:");
  EXPECT_EQ(partly, !op.rows.empty())
      << name << " has " << (op.rows.empty() ? "no rows" : "rows")
      << ", which its reason (`partly:` or not) does not say: " << reason;
  if (partly) {
    EXPECT_EQ(NamedKernels(reason), RowKernels(op))
        << name << ": the kernels its `partly:` line names are not those its "
        << "rows are from: " << reason;
    return;
  }
  EXPECT_TRUE(absl::StartsWith(reason, "no derived row"))
      << name << ": a reason of no kind the file's header names: " << reason;
}

TEST(DecoderCheckTest, EveryOpTheDecoderServesIsCheckedOrListed) {
  Table table = LoadTable();
  absl::btree_map<std::string, std::string> listed = ReadUnchecked();
  absl::btree_map<std::string, uint32_t> served = ServedOps(table);
  absl::btree_set<std::string> checked_fully;
  for (const auto &[name, opcode] : served) {
    auto op = table.ops.find(name);
    bool fully = op != table.ops.end() && CheckedFully(op->second);
    if (fully) {
      checked_fully.insert(name);
      EXPECT_FALSE(listed.contains(name))
          << name << " is checked fully now: delete its line of "
          << "decoder_unchecked.txt";
    } else {
      EXPECT_TRUE(listed.contains(name))
          << name << " (opcode " << opcode << ") is served and not checked "
          << "against every derived row: check it or list it, with a "
          << "reason, in decoder_unchecked.txt";
    }
  }
  for (const auto &[name, reason] : listed) {
    EXPECT_TRUE(served.contains(name))
        << name << " is listed but the decoder does not serve it: delete its "
        << "line of decoder_unchecked.txt";
    ExpectReasonMatchesTable(name, reason, table);
  }
  absl::PrintF("served: %d ops; checked fully: %d (%s); listed: %d\n",
               served.size(), checked_fully.size(),
               absl::StrJoin(checked_fully, " "), listed.size());
}

// The shape fusewire asks of each op it serves is one, on every pinned kernel:
// ShapeOf reads the rows fusewire is sent (and the guard of a row that only
// some sends have, such as IOCTL's struct alone for an `in_size` of 0) and
// fails where two rows disagree. The proofs take the shape of each op from the
// table too (row_shapes.h), but not this guard, so a send the kernel makes with
// different bytes than the one fusewire reads would be refused with every proof
// green.
TEST(DecoderCheckTest, EveryServedOpHasOneShapeFusewireIsSent) {
  Table table = LoadTable();
  size_t shapes = 0;
  for (const auto &[name, opcode] : ServedOps(table)) {
    auto op = table.ops.find(name);
    if (op == table.ops.end() || op->second.rows.empty()) {
      continue;
    }
    SCOPED_TRACE(name);
    ShapeOf(name, op->second);
    ++shapes;
  }
  EXPECT_GT(shapes, 30u);
}

// Each way the kernel is known to send these ops has a row on each kernel: one
// that the extractor missed is in no count.
TEST(DecoderCheckTest, EachKnownPathOfTheAsynchronousOpsHasARow) {
  std::vector<std::string> lines = absl::StrSplit(TableText(), '\n');
  struct SentBy {
    std::string_view function;
    std::string_view via;  // the callee that sends, or empty for any
    std::string_view op;
    // The releases that have the path are from `from` to before `until`.
    Release from = {};
    Release until = kNoRelease;
  };
  constexpr auto kPaths = std::to_array<SentBy>(
      {// From v6.19 to v7.1 it sends all by fuse_handle_readahead.
       {.function = "file.c:fuse_readahead#1",
        .via = "fuse_send_readpages | ",
        .op = "READ]",
        .until = {.version = 6, .minor = 19}},
       {.function = "file.c:fuse_readahead#1",
        .via = "fuse_send_readpages | ",
        .op = "READ]",
        .from = {.version = 7, .minor = 2}},
       {.function = "file.c:fuse_direct_io#1",
        .via = "fuse_send_write | ",
        .op = "WRITE]",
        .until = {.version = 7, .minor = 4}},
       {.function = "file.c:fuse_direct_io#2",
        .via = "fuse_send_read | ",
        .op = "READ]",
        .until = {.version = 7, .minor = 4}},
       {.function = "file.c:fuse_do_direct_io#1",
        .via = "fuse_send_write | ",
        .op = "WRITE]",
        .from = {.version = 7, .minor = 4}},
       {.function = "file.c:fuse_do_direct_io#2",
        .via = "fuse_send_read | ",
        .op = "READ]",
        .from = {.version = 7, .minor = 4}},
       {.function = "file.c:fuse_flush_writepages#1",
        .via = "fuse_send_writepage | ",
        .op = "WRITE]"},
       {.function = "file.c:fuse_file_put#1", .via = "", .op = "RELEASE]"},
       {.function = "file.c:fuse_file_put#2", .via = "", .op = "RELEASE]"},
       {.function = "file.c:fuse_file_put#1", .via = "", .op = "RELEASEDIR]"},
       {.function = "file.c:fuse_file_put#2", .via = "", .op = "RELEASEDIR]"},
       {.function = "ioctl.c:fuse_do_ioctl#1", .via = "", .op = "IOCTL]"},
       {.function = "ioctl.c:fuse_priv_ioctl#1", .via = "", .op = "IOCTL]"},
       {.function = "dev.c:fuse_read_single_forget#1",
        .via = "",
        .op = "FORGET]"},
       {.function = "dev.c:fuse_read_batch_forget#1",
        .via = "",
        .op = "BATCH_FORGET]"},
       {.function = "dev.c:fuse_read_interrupt#1",
        .via = "",
        .op = "INTERRUPT]"},
       {.function = "file.c:fuse_handle_readahead#1",
        .via = "fuse_send_readpages | ",
        .op = "READ]",
        .from = {.version = 6, .minor = 19}},
       {.function = "file.c:fuse_writepage_end#1",
        .via = "fuse_send_writepage | ",
        .op = "WRITE]",
        .until = {.version = 6, .minor = 16}}});
  for (const std::string &kernel : LoadTable().kernels) {
    ASSERT_OK_AND_ASSIGN(Release release, ParseRelease(kernel));
    for (const auto &[function, via, op, from, until] : kPaths) {
      if (release < from || release >= until) {
        continue;
      }
      std::string head =
          absl::StrCat(kernel, " fs/fuse/", function, " derived | via=", via);
      EXPECT_TRUE(std::ranges::any_of(
          lines,
          [&](const std::string &line) {
            return absl::StartsWith(line, head) &&
                   absl::StrContains(line, absl::StrCat("[FUSE_", op));
          }))
          << head << " of " << op;
    }
  }
}

// A shape the kernel sends only with an INIT flag fusewire does not grant:
// should one come, the decoder must refuse it, never read it as the shape it
// knows. SETXATTR's 16-byte struct (FUSE_SETXATTR_EXT) puts setxattr_flags and
// a padding where the name starts. The padding is zero (fs/fuse/xattr.c,
// fuse_setxattr clears the struct, Linux v6.12, v6.18 and v7.3-rc7; the table
// does not say so), so the name read ends in it and what is left is always
// longer than the size.
TEST(DecoderCheckTest, AShapeOfAFlagFusewireDoesNotGrantIsRefused) {
  Table table = LoadTable();
  const Op &op = table.ops.at("SETXATTR");
  absl::btree_set<std::string> kernels;
  size_t cases = 0;
  size_t failures = 0;
  for (const DerivedRow &row : op.rows) {
    if (SentToFusewire(row)) {
      continue;
    }
    ASSERT_EQ(StructBytes(row.in), sizeof(fuse_setxattr_in)) << row.kernel;
    kernels.insert(row.kernel);
    for (std::string args : Messages(row.in)) {
      if (!PlaceInRow(row.in, args).has_value()) {
        continue;
      }
      std::ranges::fill(
          std::span<char>(args).subspan(offsetof(fuse_setxattr_in, padding),
                                        sizeof(fuse_setxattr_in::padding)),
          '\0');
      ++cases;
      if (Accepts(op.value, args) && failures++ < kMaxReported) {
        ADD_FAILURE() << "accepted, " << args.size() << " bytes: " << Hex(args);
      }
    }
  }
  EXPECT_EQ(kernels, table.kernels);
  EXPECT_GT(cases, 0u);
}

// A WRITE of a kernel that was told a minor below 9: a struct without
// lock_owner, flags and padding (FUSE_COMPAT_WRITE_IN_SIZE), which fusewire,
// whose minor is later, is not sent. Read as the whole struct, the data that
// fills it is missing from what is left, which is then always shorter than the
// size says.
TEST(DecoderCheckTest, AWriteOfAnOlderMinorIsRefused) {
  Table table = LoadTable();
  const Op &op = table.ops.at("WRITE");
  absl::btree_set<std::string> kernels;
  size_t cases = 0;
  for (const DerivedRow &row : op.rows) {
    if (!row.older_minor) {
      continue;
    }
    ASSERT_EQ(StructBytes(row.in), size_t{FUSE_COMPAT_WRITE_IN_SIZE})
        << row.kernel;
    kernels.insert(row.kernel);
    for (const std::string &args : Messages(row.in)) {
      if (PlaceInRow(row.in, args).has_value()) {
        ++cases;
        EXPECT_FALSE(Accepts(op.value, args)) << Hex(args);
      }
    }
  }
  EXPECT_EQ(kernels, table.kernels);
  EXPECT_GT(cases, 0u);
}

// The first message of the shape `extended`, one that fits `plain` with some
// bytes after it, that the decoder accepts, in hex; empty when there is none.
std::string FirstExtendedAccepted(uint32_t opcode, const Shape &extended,
                                  const Shape &plain) {
  // A NUL, another byte, and a header of extensions with a group
  // (fuse_ext_header of 16 bytes and type 1) or none.
  constexpr std::string_view kHeaders(
      "\x10\0\0\0\x01\0\0\0gggggggg\0\0\0\0\0\0\0", 23);
  for (const std::string &args : Messages(plain)) {
    if (!PlaceInRow(plain, args).has_value()) {
      continue;
    }
    for (std::string_view extension :
         {std::string_view("\0", 1), std::string_view("e"),
          kHeaders.substr(0, 16), kHeaders.substr(16)}) {
      std::string message = absl::StrCat(args, extension);
      EXPECT_TRUE(PlaceInRow(extended, message).has_value());
      if (Accepts(opcode, message)) {
        return Hex(message);
      }
    }
  }
  return "";
}

// An extension comes only to a daemon granted FUSE_SECURITY_CTX or
// FUSE_CREATE_SUPP_GROUP, which fusewire is not. Its row is the row fusewire is
// sent with some bytes more, and the decoder refuses each message that is that,
// of every op that has such a row.
TEST(DecoderCheckTest, AnExtensionIsRefused) {
  Table table = LoadTable();
  absl::btree_map<std::string, uint32_t> served = ServedOps(table);
  size_t rows = 0;
  for (const auto &[name, op] : table.ops) {
    if (!served.contains(name)) {
      continue;
    }
    for (const DerivedRow &row : op.rows) {
      if (ItemOf(row.in, RowItemKind::kExtension) == nullptr) {
        continue;
      }
      ++rows;
      EXPECT_FALSE(SentToFusewire(row)) << name;
      Shape plain = row.in;
      plain.items.pop_back();
      EXPECT_EQ(plain, ShapeOf(name, op)) << name << " on " << row.kernel;
      EXPECT_EQ(FirstExtendedAccepted(op.value, row.in, plain), "")
          << name << " on " << row.kernel;
    }
  }
  EXPECT_GT(rows, 0u);
}

// The room the reply of a sized query has is what the table says counts it:
// the size a handler is given is that field, whatever its value.
TEST(DecoderCheckTest, ACountedReplysRoomIsTheSizeDecoded) {
  Table table = LoadTable();
  size_t rows = 0;
  for (const auto &[name, op] : table.ops) {
    for (const DerivedRow &row : op.rows) {
      if (!row.out_payload.has_value()) {
        continue;
      }
      const RowItem &payload = *row.out_payload;
      ++rows;
      for (const std::string &args : Messages(row.in, ValuesOf(name))) {
        // Of another op than the two, nothing says where the room is decoded.
        std::optional<size_t> expected;
        if (PlaceInRow(row.in, args).has_value()) {
          expected = PayloadSize(payload, args);
        }
        EXPECT_EQ(RoomDecoded(op.value, args), expected)
            << name << ": " << Hex(args);
      }
    }
  }
  EXPECT_GT(rows, 0u);
}

// The ops whose request is checked and whose reply's size is not, as their rows
// do not say it (`any[...]`): READLINK's is what is left of the kernel's page,
// which fuse_readlink_folio keeps in a struct the extractor does not follow
// (fs/fuse/dir.c); a caller's IOCTL's is a page, or the bytes the request says
// when they are more, of which the kernel takes no more than those
// (fs/fuse/ioctl.c, fuse_do_ioctl). A row that says it, or another that does
// not, fails here.
TEST(DecoderCheckTest, TheRepliesWhoseSizeIsNotCheckedAreTheseAlone) {
  Table table = LoadTable();
  absl::btree_set<std::string> unsaid;
  for (const auto &[name, op] : table.ops) {
    if (std::ranges::any_of(op.rows, &DerivedRow::out_unsaid)) {
      unsaid.insert(name);
    }
  }
  EXPECT_THAT(unsaid, testing::ElementsAre("IOCTL", "READLINK"));
}

// What EncodeOpen says of the open in each reply that OpenReply can ask for.
std::vector<uint32_t> OpenFlagsOfEveryReply() {
  std::vector<OpenReply> replies(1);
  auto each_with = [&replies](auto ask) {
    std::vector<OpenReply> asked = replies;
    std::ranges::for_each(asked, ask);
    replies.insert(replies.end(), asked.begin(), asked.end());
  };
  each_with([](OpenReply &open) { open.backing_id = 1; });
  each_with([](OpenReply &open) { open.no_flush = true; });
  each_with([](OpenReply &open) { open.direct_io = true; });
  each_with([](OpenReply &open) { open.parallel_direct_writes = true; });
  each_with([](OpenReply &open) { open.keep_listing = true; });
  std::vector<uint32_t> flags;
  flags.reserve(replies.size());
  for (const OpenReply &open : replies) {
    flags.push_back(std::bit_cast<fuse_open_out>(EncodeOpen(open)).open_flags);
  }
  return flags;
}

// An object that is sent as it was made, or with an OPEN's reply in it: what is
// then the opcode is no op fusewire serves, so whatever follows no handler
// runs. But FOPEN_DIRECT_IO is FUSE_LOOKUP, FOPEN_NOFLUSH is FUSE_SETLK, and
// both are FUSE_SETLKW; and a kept listing is FUSE_UNLINK, and with each of
// these FUSE_RMDIR, FUSE_BATCH_FORGET and FUSE_FALLOCATE. These may be served
// where the table derives that the object is not sent with a reply in it.
TEST(DecoderCheckTest, AnObjectSentUnfilledIsNoOpFusewireServes) {
  std::vector<uint32_t> in_reply = OpenFlagsOfEveryReply();
  absl::btree_set<uint32_t> may_be_served = {
      FUSE_LOOKUP, FUSE_SETLK,        FUSE_SETLKW,   FUSE_UNLINK,
      FUSE_RMDIR,  FUSE_BATCH_FORGET, FUSE_FALLOCATE};
  absl::btree_set<std::string> kernels;
  Table table = LoadTable();
  for (const UnfilledRow &row : table.unfilled) {
    kernels.insert(row.kernel);
    std::vector<uint32_t> opcodes = {0};
    if (row.opcode != "0[never stored]") {
      ASSERT_EQ(row.opcode, "any[fuse_open_out.open_flags]") << row.kernel;
      opcodes = in_reply;
    }
    for (uint32_t value : opcodes) {
      if (row.unsent && may_be_served.contains(value)) continue;
      EXPECT_FALSE(Serves(value)) << value;
    }
  }
  EXPECT_EQ(kernels, table.kernels);
}

// The kernel sends an IOCTL again only for a reply with FUSE_IOCTL_RETRY
// (fs/fuse/ioctl.c, fuse_do_ioctl), which no reply of fusewire's has.
TEST(DecoderCheckTest, NoIoctlIsAskedForAgain) {
  for (int32_t result : {0, -1, std::numeric_limits<int32_t>::max()}) {
    std::string reply = EncodeIoctl(result, "bytes");
    EXPECT_EQ(
        Load<fuse_ioctl_out>(reply, {.offset = 0, .size = reply.size()}).flags,
        0u);
  }
}

// Nobody waits for a reply of the rows with `noreply:1`, and of no others.
TEST(DecoderCheckTest, ARequestAwaitsAReplyWhenItsRowSaysSo) {
  size_t rows = 0;
  for (const auto &[name, op] : LoadTable().ops) {
    for (const DerivedRow &row : op.rows) {
      ++rows;
      EXPECT_EQ(AwaitsReply(op.value), !row.noreply)
          << name << " on " << row.kernel;
    }
  }
  EXPECT_GT(rows, 0u);
}

// The fields of a header built by hand that are not zero. fusewire reads the
// node of a FORGET from it, and nothing but the opcode and the length of the
// two others', whose nodes and target are in their arguments
// (fusewire/device_messages.cc).
TEST(DecoderCheckTest, TheHeadersBuiltByHandHaveWhatFusewireReads) {
  absl::btree_map<std::string, absl::btree_set<std::string>> headers;
  std::string table = TableText();
  for (std::string_view line : absl::StrSplit(table, '\n')) {
    std::vector<std::string_view> fields = absl::StrSplit(line, " | ");
    std::string_view header = FieldOf(fields, "header=");
    if (!header.empty() && !line.starts_with('#')) {
      headers[NameOfOp(FieldOf(fields, "op="))].emplace(header);
    }
  }
  using testing::ElementsAre;
  using testing::Pair;
  EXPECT_THAT(
      headers,
      ElementsAre(Pair("BATCH_FORGET", ElementsAre("len,opcode,unique")),
                  Pair("FORGET", ElementsAre("len,nodeid,opcode,unique")),
                  Pair("INTERRUPT", ElementsAre("len,opcode,unique"))));
}

// The ops whose reply's payload must be as long as the request says, or the
// kernel refuses it (out_argvar:0; fs/fuse/dev.c, copy_out_args): the ioctls
// the kernel makes itself, fuse_priv_ioctl's. That a handler's reply is, is not
// this test's.
TEST(DecoderCheckTest, ThePayloadsThatMustFillTheirRoomAreTheseAlone) {
  Table table = LoadTable();
  absl::btree_set<std::string> exact;
  absl::btree_set<std::string> cut_short;
  for (const auto &[name, op] : table.ops) {
    if (std::ranges::any_of(op.rows, &DerivedRow::out_exact)) {
      exact.insert(name);
    }
    if (std::ranges::any_of(op.rows, &DerivedRow::out_short)) {
      cut_short.insert(name);
    }
  }
  EXPECT_THAT(exact, testing::ElementsAre("IOCTL"));
  // And the struct of these replies is one that an older daemon may cut short:
  // INIT's, of which fusewire's is whole, and that of an OPEN, to which v7.4
  // added backing_id_64. What is cut off stays 0, which is what v7.4 asks of
  // that field unless INIT granted a flag that fusewire does not know
  // (fs/fuse/iomode.c, fuse_file_passthrough_open). Their sizes are compared
  // below.
  EXPECT_THAT(cut_short, testing::ElementsAre("CREATE", "INIT", "OPEN",
                                              "OPENDIR", "TMPFILE"));
}

// The longest name that a READDIRPLUS's entry may have on each kernel. No
// proof: this compares two constants with the table, which is a file.
TEST(DecoderCheckTest, TheLongestNamesAreTheKernels) {
  absl::btree_map<std::string, std::string> refused;
  std::string table = TableText();
  for (std::string_view line : absl::StrSplit(table, '\n')) {
    std::vector<std::string_view> words =
        absl::StrSplit(line, absl::MaxSplits(' ', 1));
    if (words.size() != 2 ||
        !absl::ConsumePrefix(&words[1],
                             "fs/fuse/readdir.c:parse_dirplusfile reply#1 "
                             "if `!dirent->namelen || dirent->namelen > "
                             "FUSE_NAME_MAX`, which is `!dirent->namelen || "
                             "dirent->namelen > ")) {
      continue;
    }
    refused.emplace(words[0], words[1].substr(0, words[1].find('`')));
  }
  absl::btree_set<std::string> kernels;
  absl::btree_set<std::string> limits;
  for (const auto &[kernel, limit] : refused) {
    kernels.insert(kernel);
    limits.insert(limit);
  }
  EXPECT_THAT(kernels, testing::Eq(LoadTable().kernels));
  EXPECT_THAT(limits, testing::ElementsAre(
                          "(4096 - 1)",
                          testing::Eq(absl::StrCat(kLongestNameEverywhere))));
  EXPECT_THAT(kLongestName, testing::Eq(4096 - 1));
}

TEST(DecoderCheckTest, AnOpOfTheTableFusewireDoesNotServeIsAnsweredEnosys) {
  Table table = LoadTable();
  absl::btree_map<std::string, uint32_t> served = ServedOps(table);
  size_t cases = 0;
  for (const auto &[name, op] : table.ops) {
    if (op.rows.empty() || served.contains(name)) {
      continue;
    }
    for (const std::string &args : Messages(ShapeOf(name, op))) {
      ++cases;
      std::vector<char> storage;
      absl::StatusOr<DecodedRequest> decoded = Decode(op.value, args, storage);
      EXPECT_TRUE(decoded.ok() &&
                  std::holds_alternative<UnsupportedRequest>(decoded->body))
          << name << " on " << args.size() << " bytes: " << Hex(args);
    }
  }
  EXPECT_GT(cases, 0u);
}

// The size of the body each encoder returns, which is a type's constant.
template <typename Bytes>
constexpr size_t BodySize(const Bytes &) {
  return std::tuple_size_v<Bytes>;
}

TEST(DecoderCheckTest, TheRepliesAreTheSizeTheTableGives) {
  struct stat attr = {};
  struct statvfs stats = {};
  absl::btree_map<std::string, size_t> encoded = {
      {"GETATTR", BodySize(EncodeAttr(attr, absl::ZeroDuration()))},
      {"SETATTR", BodySize(EncodeAttr(attr, absl::ZeroDuration()))},
      {"POLL", BodySize(EncodePoll(0))},
      {"GETLK", BodySize(EncodeLock(std::nullopt))},
      {"STATX",
       BodySize(EncodeStatx(attr, std::nullopt, absl::ZeroDuration()))},
      {"STATFS", BodySize(EncodeStatfs(stats))},
      {"LSEEK", BodySize(EncodeLseek(0))},
      {"COPY_FILE_RANGE", BodySize(EncodeCopied(CopyWidth::kNarrow, 0))},
      {"COPY_FILE_RANGE_64", BodySize(EncodeCopied(CopyWidth::kWide, 0))},
      {"IOCTL", EncodeIoctl(0, "").size()},
      {"GETXATTR", BodySize(EncodeXattrSize(0))},
      {"LISTXATTR", BodySize(EncodeXattrSize(0))},
      {"LOOKUP", BodySize(EncodeEntry({}))},
      {"MKNOD", BodySize(EncodeEntry({}))},
      {"MKDIR", BodySize(EncodeEntry({}))},
      {"SYMLINK", BodySize(EncodeEntry({}))},
      {"LINK", BodySize(EncodeEntry({}))},
      {"CREATE", BodySize(EncodeCreate({}, {}))},
      {"TMPFILE", BodySize(EncodeCreate({}, {}))},
      {"OPEN", BodySize(EncodeOpen({}))},
      {"OPENDIR", BodySize(EncodeOpen({}))},
      {"WRITE", BodySize(EncodeWritten(0))},
      {"INIT", BodySize(EncodeInit(InitGrants(InitOffer{}), InitLimits{}))},
  };
  Table table = LoadTable();
  absl::btree_map<std::string, uint32_t> served = ServedOps(table);
  size_t compared = 0;
  for (const auto &[name, opcode] : served) {
    auto op = table.ops.find(name);
    if (op == table.ops.end()) {
      continue;
    }
    for (const DerivedRow &row : op->second.rows) {
      if (row.out_bytes == 0) {
        continue;
      }
      auto encoder = encoded.find(name);
      ASSERT_NE(encoder, encoded.end())
          << name << " has a reply of " << row.out_bytes << " bytes on "
          << row.kernel << " and no encoder is named here";
      // Where the kernel lets the struct be cut short, fusewire's is no longer
      // than it, and as long as another kernel's that must be whole.
      if (row.out_short &&
          !std::ranges::all_of(op->second.rows, &DerivedRow::out_short)) {
        EXPECT_LE(encoder->second, row.out_bytes)
            << name << " on " << row.kernel;
      } else {
        EXPECT_EQ(encoder->second, row.out_bytes)
            << name << " on " << row.kernel;
      }
      ++compared;
    }
  }
  absl::PrintF("%d reply sizes compared\n", compared);
  EXPECT_GT(compared, 0u);
}

}  // namespace
}  // namespace dcfs
