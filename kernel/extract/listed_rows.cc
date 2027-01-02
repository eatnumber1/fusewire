// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/listed_rows.h"

#include <cstddef>
#include <string>
#include <string_view>

#include "absl/container/btree_set.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "kernel/extract/releases.h"

namespace dcfs {

absl::StatusOr<absl::btree_set<std::string>> RowsOfKind(std::string_view table,
                                                        std::string_view kind) {
  ASSIGN_OR_RETURN(std::string rows, RowsOfEachTable(table));
  std::string begins = absl::StrCat(kind, " ");
  absl::btree_set<std::string> found;
  for (std::string_view row : absl::StrSplit(rows, '\n', absl::SkipEmpty())) {
    row.remove_prefix(row.find(' ') + 1);  // the release
    if (absl::ConsumePrefix(&row, begins)) {
      found.emplace(row);
    }
  }
  return found;
}

absl::StatusOr<absl::btree_set<std::string>> RowsWithReasons(
    std::string_view list) {
  constexpr std::string_view kBetween = " | ";
  absl::btree_set<std::string> found;
  for (std::string_view line : absl::StrSplit(list, '\n', absl::SkipEmpty())) {
    if (line.starts_with('#')) {
      continue;
    }
    size_t at = line.rfind(kBetween);
    if (at == std::string_view::npos || at + kBetween.size() == line.size()) {
      return bedrock::InvalidArgumentErrorBuilder()
             << "no `ROW | WHY`: " << line;
    }
    found.emplace(line.substr(0, at));
  }
  return found;
}

}  // namespace dcfs
