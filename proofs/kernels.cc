// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "proofs/kernels.h"

#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

// The kernel of `RELEASE ARCHITECTURE`, with the rows that x86-64 has.
absl::StatusOr<ReleaseTable> KernelOfLine(
    const std::vector<ReleaseTable> &tables, std::string_view line) {
  std::pair<std::string_view, std::string_view> names =
      absl::StrSplit(line, absl::MaxSplits(' ', 1));
  ASSIGN_OR_RETURN(Release release, ParseRelease(names.first));
  auto table = absl::c_find_if(tables, [&](const ReleaseTable &one) {
    return absl::c_linear_search(one.releases, release);
  });
  if (names.second.empty() || table == tables.end()) {
    return InvalidArgumentErrorBuilder()
           << "no architecture of a release of the table: " << line;
  }
  return ReleaseTable{.releases = {release}, .rows = table->rows};
}

// `FILE:FUNC asks COND`: a row of reply_conditions.txt, whose differences are
// in architectures.txt too.
bool IsOfReplyConditions(std::string_view row) {
  std::vector<std::string_view> words =
      absl::StrSplit(row, absl::MaxSplits(' ', 2));
  return words.size() > 1 && words[1] == "asks";
}

// Takes `- RELEASE ROW` from the rows of `kernel`, or adds `+ RELEASE ROW`.
absl::Status ChangeRow(std::string_view line, ReleaseTable &kernel) {
  bool adds = absl::StartsWith(line, "+ ");
  std::string_view row = line.substr(2);
  if (!absl::ConsumePrefix(&row,
                           absl::StrCat(Name(kernel.releases.front()), " "))) {
    return InvalidArgumentErrorBuilder()
           << "a row of another release: " << line;
  }
  if (IsOfReplyConditions(row)) return absl::OkStatus();
  auto place = absl::c_find(kernel.rows, row);
  if (adds) {
    kernel.rows.emplace_back(row);
  } else if (place == kernel.rows.end()) {
    return InvalidArgumentErrorBuilder()
           << "a row that the table does not have: " << line;
  } else {
    kernel.rows.erase(place);
  }
  return absl::OkStatus();
}

}  // namespace

absl::StatusOr<std::vector<ReleaseTable>> KernelsOf(
    std::string_view table, std::string_view architectures) {
  ASSIGN_OR_RETURN(std::vector<ReleaseTable> tables, SplitTables(table));
  std::vector<ReleaseTable> others;
  for (std::string_view line :
       absl::StrSplit(architectures, '\n', absl::SkipEmpty())) {
    if (absl::StartsWith(line, "#")) continue;
    if (!absl::StartsWith(line, "+ ") && !absl::StartsWith(line, "- ")) {
      ASSIGN_OR_RETURN(ReleaseTable kernel, KernelOfLine(tables, line));
      others.push_back(std::move(kernel));
      continue;
    }
    if (others.empty()) {
      return InvalidArgumentErrorBuilder()
             << "a row of no architecture: " << line;
    }
    RETURN_IF_ERROR(ChangeRow(line, others.back()));
  }
  if (others.empty()) {
    return InvalidArgumentErrorBuilder() << "no architecture but x86-64";
  }
  for (ReleaseTable &kernel : others) {
    absl::c_sort(kernel.rows);
    tables.push_back(std::move(kernel));
  }
  return tables;
}

}  // namespace dcfs
