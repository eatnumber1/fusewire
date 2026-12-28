// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// One file for the tables of many releases of Linux. It has each distinct row
// once, after the releases that have it:
//   releases 6.14 6.14.1 6.14.2
//   releases 6.15
//   6.14-6.14.1,6.15- fs/fuse/dir.c:fuse_rmdir#1 derived | ...
// The `releases` lines name every release, one line for each series, in the
// order of their numbers. `A-B` is each of those from A to B, and `A-` each
// from A on, so that a new release does not change the rows it still has.
#ifndef KERNEL_EXTRACT_RELEASES_H_
#define KERNEL_EXTRACT_RELEASES_H_

#include <compare>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"

namespace dcfs {

// A release of Linux: `6.14` has the patch 0.
struct Release {
  int version = 0;
  int minor = 0;
  int patch = 0;

  auto operator<=>(const Release &other) const = default;
};

// `6.14` or `6.14.11`.
std::string Name(const Release &release);

// The release of that name. An error for any other text, `6.14.0` and `7.5-rc1`
// included.
absl::StatusOr<Release> ParseRelease(std::string_view name);

// A table, whose rows do not say their release, and the releases that have it.
struct ReleaseTable {
  std::vector<Release> releases;
  std::vector<std::string> rows;

  bool operator==(const ReleaseTable &other) const = default;
};

// The lines of the file of `tables`: the `releases` lines, then the rows,
// sorted bytewise by what follows their releases. A row that a table has twice
// is there twice. An error when two of the tables are of one release.
absl::StatusOr<std::string> MergeTables(std::span<const ReleaseTable> tables);

// The distinct tables of a file of MergeTables, whose comments are left out: by
// their first releases, each with its releases in order and its rows sorted.
// An error for a file that MergeTables does not make.
absl::StatusOr<std::vector<ReleaseTable>> SplitTables(std::string_view file);

// The distinct tables of `file`, as SplitTables, in one text: each row after
// the first release that has the table, `6.14 ROW`.
absl::StatusOr<std::string> RowsOfEachTable(std::string_view file);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_RELEASES_H_
