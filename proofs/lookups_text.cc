// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "proofs/lookups_text.h"

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

using Names = absl::btree_set<std::string_view>;

// Why a function counts no lookup of an entry: what its row has after `none
// if`, without what the macros stand for. Its attributes are invalid:
constexpr auto kInvalid = std::to_array<std::string_view>({
    "`fuse_invalid_attr(&outarg.attr)`",
    "`fuse_invalid_attr(&outarg->attr)`",
    "`fuse_invalid_attr(&outentry.attr)`",
});
// Or only its type is another than it asked for.
constexpr auto kOfType = std::to_array<std::string_view>({
    "`(outarg.attr.mode ^ mode) & S_IFMT`",
    "not `S_ISREG(outentry.attr.mode)`",
});
// Or there is no node, or its name is refused.
constexpr auto kOfNodeOrName = std::to_array<std::string_view>({
    "`invalid_nodeid(outarg.nodeid)`",
    "`invalid_nodeid(outentry.nodeid)`",
    "not `direntplus->entry_out.nodeid`",
    "not `outarg->nodeid`",
    "not `outarg.nodeid`",
    "`dirent->namelen > FUSE_NAME_MAX`",
    "`memchr(dirent->name, '/', dirent->namelen)`",
    "`name.len == 1` and `name.name[0] == '.'`",
    "`name.len == 2` and `name.name[0] == '.'` and `name.name[1] == '.'`",
    "`reclen > nbytes`",
    "not `dirent->namelen`",
});

// What the kernels do, by the requests that lead to it.
struct Lookups {
  Names drops_invalid;
  Names takes_invalid;
  Names by_queue;
  Names by_request;
  bool evict_forgets_all = true;
};

// What `part` says after the first of `prefixes` that it begins with, or "".
std::string_view After(std::string_view part,
                       std::span<const std::string_view> prefixes) {
  for (std::string_view prefix : prefixes) {
    if (absl::ConsumePrefix(&part, prefix)) return part;
  }
  return "";
}

// What a function does with entries that are invalid in some way.
struct Invalid {
  bool dropped = false;
  bool taken = true;
};

// Adds what a function refuses an entry for. False if it is not known.
bool AddRefusal(std::string_view condition, Invalid &invalid) {
  condition = condition.substr(0, condition.find(", which is "));
  if (absl::c_linear_search(kInvalid, condition)) {
    invalid = {.dropped = true, .taken = false};
    return true;
  }
  if (absl::c_linear_search(kOfType, condition)) {
    invalid.dropped = true;
    return true;
  }
  return absl::c_linear_search(kOfNodeOrName, condition);
}

// Adds `FILE:FUNC | one; none if COND | forgets=WAYS | for=NAME, NAME`.
absl::Status AddLookup(std::string_view row, Lookups &lookups) {
  constexpr std::string_view kNone[] = {"none if ",
                                        "none, nor of those after it, if "};
  constexpr std::string_view kForgets[] = {"forgets="};
  constexpr std::string_view kFor[] = {"for="};
  // FILE:FUNC, WHAT, forgets=WAYS, for=NAMES: a `lookup` row of table.txt.
  constexpr size_t kWhat = 1;
  constexpr size_t kWays = 2;    // after kWhat
  constexpr size_t kNames = 3;   // after kWays
  constexpr size_t kFields = 4;  // the last is kNames
  // An inode that the kernel makes itself.
  if (absl::EndsWith(row, ", which no reply has")) return absl::OkStatus();
  auto unread = [row](std::string_view what) {
    return InvalidArgumentErrorBuilder()
           << "a row of a lookup this cannot read, `" << what << "`: " << row;
  };
  std::vector<std::string_view> fields = absl::StrSplit(row, " | ");
  if (fields.size() != kFields) return unread("its fields");
  std::vector<std::string_view> parts = absl::StrSplit(fields[kWhat], "; ");
  if (parts.front() != "one") return unread(parts.front());
  Invalid invalid;
  for (std::string_view part : std::span(parts).subspan(1)) {
    if (!AddRefusal(After(part, kNone), invalid)) return unread(part);
  }
  Names requests = absl::StrSplit(After(fields[kNames], kFor), ", ");
  if (requests.contains("")) return unread(fields[kNames]);
  if (invalid.dropped) {
    lookups.drops_invalid.insert(requests.begin(), requests.end());
  }
  if (invalid.taken) {
    lookups.takes_invalid.insert(requests.begin(), requests.end());
  }
  for (std::string_view way :
       absl::StrSplit(After(fields[kWays], kForgets), ',')) {
    if (way == "queue") {
      lookups.by_queue.insert(requests.begin(), requests.end());
    } else if (way == "request") {
      lookups.by_request.insert(requests.begin(), requests.end());
    } else if (way != "-") {
      return unread(fields[kWays]);
    }
  }
  return absl::OkStatus();
}

// Adds the rows of one kernel.
absl::Status AddKernel(const ReleaseTable &table, Lookups &lookups) {
  bool looks_up = false;
  bool evicts = false;
  for (std::string_view row : table.rows) {
    if (absl::ConsumePrefix(&row, "lookup ")) {
      RETURN_IF_ERROR(AddLookup(row, lookups));
      looks_up = true;
    } else if (absl::ConsumePrefix(&row, "forget ")) {
      // Of the node that a submount is of, which fusewire never has.
      if (absl::StartsWith(row,
                           "fs/fuse/inode.c:fuse_cleanup_submount_lookup | ")) {
        continue;
      }
      if (!absl::ConsumePrefix(
              &row, "fs/fuse/inode.c:fuse_evict_inode | `fi->nodeid` | ")) {
        return InvalidArgumentErrorBuilder()
               << "a row of a FORGET this cannot read: " << row;
      }
      // That it asks for SB_ACTIVE too is of an unmount.
      lookups.evict_forgets_all &=
          row == "`fi->nlookup` | after asking `fi->nlookup`" ||
          absl::StartsWith(row,
                           "`fi->nlookup` | after asking `fi->nlookup`, "
                           "`inode->i_sb->s_flags & SB_ACTIVE`, which is ");
      evicts = true;
    }
  }
  if (looks_up && evicts) return absl::OkStatus();
  return InvalidArgumentErrorBuilder()
         << Name(table.releases.front()) << " has no row of "
         << (looks_up ? "an inode that it lets go of" : "a lookup");
}

std::string SetOf(const Names &names) {
  if (names.empty()) return "{}";
  return absl::StrCat("{\n  \"", absl::StrJoin(names, "\",\n  \""), "\"}");
}

}  // namespace

absl::StatusOr<std::string> KernelLookupsModule(
    std::span<const ReleaseTable> tables) {
  if (tables.empty()) {
    return InvalidArgumentErrorBuilder() << "the table has no kernel";
  }
  Lookups lookups;
  for (const ReleaseTable &table : tables) {
    RETURN_IF_ERROR(AddKernel(table, lookups));
  }
  return absl::StrCat(
      R"(\* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
\* Generated by table_header_gen from kernel/extract: do not edit.
--------------------------- MODULE kernel_lookups ---------------------------
\* The requests with a reply of which some function of some kernel drops an
\* entry with attributes that it refuses: it counts no lookup, and no FORGET
\* comes.
DropsInvalidAnyKernel == )",
      SetOf(lookups.drops_invalid), R"(

\* Those where some function of some kernel does not: it counts a lookup of
\* such an entry, or gives it back.
TakesInvalidAnyKernel == )",
      SetOf(lookups.takes_invalid), R"(

\* Those where some kernel gives back the lookup of an entry that it cannot
\* use in the queue of the FORGETs.
ForgetsByQueueAnyKernel == )",
      SetOf(lookups.by_queue), R"(

\* Those where some kernel does so in a request.
ForgetsByRequestAnyKernel == )",
      SetOf(lookups.by_request), R"(

\* Whether each kernel gives back all lookups of an inode that it lets go of,
\* while the file system is mounted.
EvictForgetsAllEveryKernel == )",
      lookups.evict_forgets_all ? "TRUE" : "FALSE", R"(
=============================================================================
)");
}

}  // namespace dcfs
