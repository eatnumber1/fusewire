// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The rows of table.txt that each say what the extractor does not know, and the
// lists of them, which say of each why not: unfollowed_stores.txt.
#ifndef KERNEL_EXTRACT_LISTED_ROWS_H_
#define KERNEL_EXTRACT_LISTED_ROWS_H_

#include <string>
#include <string_view>

#include "absl/container/btree_set.h"
#include "absl/status/statusor.h"

namespace dcfs {

// What the rows of `kind` say after it, in any release. `table` is table.txt.
absl::StatusOr<absl::btree_set<std::string>> RowsOfKind(std::string_view table,
                                                        std::string_view kind);

// The rows that `list` has, each a line `ROW | WHY` but for its comments. An
// error for a line that says no WHY.
absl::StatusOr<absl::btree_set<std::string>> RowsWithReasons(
    std::string_view list);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_LISTED_ROWS_H_
