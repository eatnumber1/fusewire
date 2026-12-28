// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "bedrock/status.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

std::vector<std::string> SortedLines(std::string_view text) {
  std::vector<std::string> lines;
  for (std::string_view line : absl::StrSplit(text, '\n', absl::SkipEmpty())) {
    lines.emplace_back(line);
  }
  std::ranges::sort(lines);
  return lines;
}

// Whether `row` has `text` where no backtick is open, which quotes C source.
bool SaysOutsideQuotes(std::string_view row, std::string_view text) {
  for (size_t at = row.find(text); at != std::string_view::npos;
       at = row.find(text, at + 1)) {
    if (std::ranges::count(row.substr(0, at), '`') % 2 == 0) {
      return true;
    }
  }
  return false;
}

// The comment lines of `file`.
std::string HeaderOf(std::string_view file) {
  std::string header;
  for (std::string_view line : absl::StrSplit(file, '\n', absl::SkipEmpty())) {
    if (line.front() == '#') {
      absl::StrAppend(&header, line, "\n");
    }
  }
  return header;
}

}  // namespace

absl::StatusOr<std::optional<OpField>> OpFieldOf(std::string_view row) {
  constexpr std::string_view kOp = " | op=";
  // An open backtick would make every field after it look quoted.
  if (absl::StrContains(row, kOp) && std::ranges::count(row, '`') % 2 != 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("an open backtick in the row: ", row));
  }
  for (size_t at = row.find(kOp); at != std::string_view::npos;
       at = row.find(kOp, at + 1)) {
    // Inside backticks is quoted C source, not a field.
    if (std::ranges::count(row.substr(0, at), '`') % 2 != 0) {
      continue;
    }
    std::string_view field = row.substr(at + kOp.size());
    field = field.substr(0, field.find(" | "));
    int64_t value = 0;
    if (!absl::SimpleAtoi(field.substr(0, field.find('[')), &value)) {
      return absl::InvalidArgumentError(
          absl::StrCat("op= is not a number in the row: ", row));
    }
    return OpField{.value = value, .text = std::string(field)};
  }
  return std::nullopt;
}

absl::Status AllDerived(std::string_view kernel,
                        std::span<const std::string> rows) {
  std::string missing;
  for (std::string_view row : rows) {
    if (SaysOutsideQuotes(row, " not derived") ||
        SaysOutsideQuotes(row, " not modelled") ||
        (absl::StrContains(row, kUnfilledRow) &&
         !absl::StrContains(row, kUnsent))) {
      absl::StrAppend(&missing, "\n", row);
    }
  }
  if (missing.empty()) {
    return absl::OkStatus();
  }
  return bedrock::FailedPreconditionErrorBuilder()
         << kernel
         << ": the analysis cannot derive all of the table:" << missing;
}

RowKind KindOf(std::string_view line) {
  return absl::StrContains(line, kAskedRow) ? RowKind::kCondition
                                            : RowKind::kTable;
}

absl::StatusOr<std::string> BuildFile(std::string_view old_file,
                                      const std::vector<std::string> &row_texts,
                                      RowKind kind) {
  std::vector<ReleaseTable> tables;
  for (const std::string &text : row_texts) {
    absl::btree_set<std::string_view> names;
    std::vector<std::string> rows;
    for (std::string_view line :
         absl::StrSplit(text, '\n', absl::SkipEmpty())) {
      std::pair<std::string_view, std::string_view> parts =
          absl::StrSplit(line, absl::MaxSplits(' ', 1));
      names.insert(parts.first);
      if (KindOf(line) == kind) {
        rows.emplace_back(parts.second);
      }
    }
    if (names.size() != 1) {
      return bedrock::InvalidArgumentErrorBuilder()
             << "the rows of one kernel are of these: "
             << absl::StrJoin(names, ", ");
    }
    ASSIGN_OR_RETURN(Release release, ParseRelease(*names.begin()));
    tables.push_back({.releases = {release}, .rows = std::move(rows)});
  }
  ASSIGN_OR_RETURN(std::string rows, MergeTables(tables));
  return absl::StrCat(HeaderOf(old_file), rows);
}

std::string ArchitecturesFile(std::string_view old_file,
                              std::span<const ArchitectureRows> architectures) {
  std::string file = HeaderOf(old_file);
  for (const ArchitectureRows &each : architectures) {
    absl::StrAppend(&file, each.name, "\n", DiffTable(each.x86_64, each.rows));
  }
  return file;
}

std::string DiffTable(std::string_view expected, std::string_view actual) {
  std::vector<std::string> want = SortedLines(expected);
  std::vector<std::string> got = SortedLines(actual);
  std::string diff;
  size_t w = 0;
  size_t g = 0;
  while (w < want.size() || g < got.size()) {
    if (g == got.size() || (w < want.size() && want[w] < got[g])) {
      absl::StrAppend(&diff, "- ", want[w++], "\n");
    } else if (w == want.size() || got[g] < want[w]) {
      absl::StrAppend(&diff, "+ ", got[g++], "\n");
    } else {
      ++w;
      ++g;
    }
  }
  return diff;
}

std::string TableMismatch(std::string_view expected, std::string_view actual,
                          std::string_view regenerate) {
  return absl::StrCat(
      "the kernels' own fs/fuse source gives a table that differs from the "
      "checked-in one (- checked in, + from the kernels):\n",
      DiffTable(expected, actual), "fix: regenerate with ", regenerate, "\n");
}

}  // namespace dcfs
