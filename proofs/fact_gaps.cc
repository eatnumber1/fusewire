// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "proofs/fact_gaps.h"

#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/no_destructor.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/status.h"
#include "kernel/extract/releases.h"
#include "kernel/extract/row_gaps.h"

namespace dcfs {
namespace {

absl::StatusOr<std::vector<std::string_view>> RowsOf(std::string_view kind) {
  std::span<const FactRows> facts = EachFactRows();
  auto fact = absl::c_find_if(
      facts, [&](const FactRows &one) { return one.kind == kind; });
  if (fact == facts.end()) {
    return InvalidArgumentErrorBuilder() << "no kind of fact: " << kind;
  }
  return fact->rows;
}

bool HasId(std::span<const RowGap> gaps, std::string_view id) {
  return absl::c_any_of(gaps, [&](const RowGap &gap) { return gap.id == id; });
}

// Those of `rows` of which no line of `gaps` is, not even one that there is no
// gap.
std::vector<std::string> RowsWithoutALine(
    std::span<const std::string_view> rows, std::span<const RowGap> gaps) {
  std::vector<std::string> wrong;
  for (std::string_view row : rows) {
    if (absl::c_none_of(gaps,
                        [&](const RowGap &gap) { return gap.kind == row; })) {
      wrong.push_back(absl::StrCat("no line is of the rows `", row, "`"));
    }
  }
  return wrong;
}

// The gaps that are in neither list of `said`, and those in both.
std::vector<std::string> NotSaidOnce(const Said &said,
                                     std::span<const RowGap> gaps) {
  std::vector<std::string> wrong;
  for (const RowGap &gap : gaps) {
    if (gap.id.empty()) continue;
    bool owed = absl::c_linear_search(said.owed, gap.id);
    if (owed != absl::c_linear_search(said.not_owed, gap.id)) continue;
    wrong.push_back(absl::StrCat(
        "`", gap.kind, " | ", gap.id, " | ", gap.words, "` is ",
        owed ? "both in `owed` and in `not_owed`"
             : "neither in `owed` nor, with the reason, in `not_owed`"));
  }
  return wrong;
}

}  // namespace

std::span<const FactRows> EachFactRows() {
  static const absl::NoDestructor<std::vector<FactRows>> kFacts({
      {.kind = "shapes", .rows = {"compat", "derived", "init", "ring"}},
      {.kind = "rules", .rows = {"reply", "rule"}},
      {.kind = "names", .rows = {"reply", "rule"}},
      {.kind = "enosys", .rows = {"enosys"}},
      {.kind = "init", .rows = {"init"}},
      {.kind = "lookups", .rows = {"forget", "lookup"}},
      {.kind = "len", .rows = {"header"}},
      {.kind = "interrupts", .rows = {"interrupts"}},
      {.kind = "zeros", .rows = {"field"}},
      {.kind = "flags", .rows = {"field", "init", "stores"}},
  });
  return *kFacts;
}

absl::StatusOr<std::vector<ReleaseTable>> TablesOfFact(
    std::string_view kind, std::vector<ReleaseTable> tables) {
  ASSIGN_OR_RETURN(std::vector<std::string_view> rows, RowsOf(kind));
  for (ReleaseTable &table : tables) {
    std::erase_if(table.rows, [&](const std::string &row) {
      return !absl::c_linear_search(rows, KindOfRow(row));
    });
  }
  return tables;
}

absl::StatusOr<std::vector<std::string>> WrongInWhatIsSaid(
    std::string_view kind, const Said &said, std::span<const RowGap> gaps) {
  ASSIGN_OR_RETURN(std::vector<std::string_view> rows, RowsOf(kind));
  rows.push_back(kEveryKind);
  std::vector<RowGap> of_its_rows;
  absl::c_copy_if(
      gaps, std::back_inserter(of_its_rows),
      [&](const RowGap &gap) { return absl::c_linear_search(rows, gap.kind); });
  std::vector<std::string> wrong = RowsWithoutALine(rows, of_its_rows);
  absl::c_move(NotSaidOnce(said, of_its_rows), std::back_inserter(wrong));
  for (const std::string &id : said.not_owed) {
    if (!HasId(of_its_rows, id)) {
      wrong.push_back(absl::StrCat(
          id, " is in `not_owed`, and no gap of the rows that it reads"));
    }
  }
  for (const std::string &id : said.owed) {
    if (id.starts_with('G') && !HasId(gaps, id)) {
      wrong.push_back(absl::StrCat(id, " is in `owed`, and no gap any more"));
    }
  }
  return wrong;
}

}  // namespace dcfs
