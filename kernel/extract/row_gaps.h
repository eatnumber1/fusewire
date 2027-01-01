// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What is not shown of each kind of row of table.txt (row_gaps.txt).
#ifndef KERNEL_EXTRACT_ROW_GAPS_H_
#define KERNEL_EXTRACT_ROW_GAPS_H_

#include <compare>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"

namespace dcfs {

// The kind of what is not shown of any row, whatever its kind is.
inline constexpr std::string_view kEveryKind = "*";

// A line of row_gaps.txt: of the rows of `kind` it is not shown that `words`
// hold, which is the gap `id` of the ledger. `id` is empty for a kind of which
// no gap is known but those of kEveryKind, which have lines of their own: they
// are owed of this kind too.
struct RowGap {
  std::string kind = {};
  std::string id = {};
  std::string words = {};

  auto operator<=>(const RowGap &other) const = default;
};

// The lines of `file`, without its comments. An error for one of another form,
// and for a kind that has both a gap and none.
absl::StatusOr<std::vector<RowGap>> ReadRowGaps(std::string_view file);

// The kind of `row`, a row of table.txt after its releases: the word before its
// number, `reply` of `fs/fuse/dev.c:f#2 reply#3 if ...`.
std::string_view KindOfRow(std::string_view row);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_ROW_GAPS_H_
