// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "proofs/reply_rows.h"

#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

// What `rest` has before the first `end`, which are both taken from it.
std::string_view TakeTo(std::string_view end, std::string_view &rest) {
  std::pair<std::string_view, std::string_view> parts =
      absl::StrSplit(rest, absl::MaxSplits(end, 1));
  rest = parts.second;
  return parts.first;
}

// Takes `C` or `C`, which is `D` after its first quote.
std::string_view TakeCondition(std::string_view &rest) {
  std::string_view condition = TakeTo("`", rest);
  if (absl::ConsumePrefix(&rest, ", which is `")) return TakeTo("`", rest);
  return condition;
}

absl::Status CannotRead(std::string_view row) {
  return InvalidArgumentErrorBuilder()
         << "a rule of a reply this cannot read: " << row;
}

absl::StatusOr<Side> SideOf(std::string_view text, std::string_view row) {
  Side side;
  std::string_view ends = TakeTo(", and ", text);
  side.also = text;
  for (std::string_view end : absl::StrSplit(ends, " or ")) {
    absl::ConsumePrefix(&end, "returns ");
    if (end == "goes on" || end == "0") {
      side.may_go_on = true;
    } else if (absl::StartsWith(end, "-E")) {
      side.errors.push_back(end);
    } else {
      return CannotRead(row);
    }
  }
  return side;
}

absl::StatusOr<Rule> RuleOf(std::string_view row) {
  std::string_view rest = row;
  std::string_view before = TakeTo("`", rest);
  Rule rule;
  rule.condition = TakeCondition(rest);
  rule.row = row;
  if (absl::ConsumePrefix(&rest, " where ")) {
    do {
      bool holds = !absl::ConsumePrefix(&rest, "not ");
      if (!absl::ConsumePrefix(&rest, "`")) return CannotRead(row);
      rule.where.push_back({.condition = TakeCondition(rest), .holds = holds});
    } while (absl::ConsumePrefix(&rest, ", "));
  }
  std::string_view then = TakeTo(" | else ", rest);
  std::string_view otherwise = TakeTo(" | for=", rest);
  if (!absl::EndsWith(before, " if ") || absl::EndsWith(before, " holds if ") ||
      !absl::ConsumePrefix(&then, " | then ")) {
    return CannotRead(row);
  }
  ASSIGN_OR_RETURN(rule.then, SideOf(then, row));
  ASSIGN_OR_RETURN(rule.otherwise, SideOf(otherwise, row));
  return rule;
}

}  // namespace

std::string Text(const Guard &guard) {
  return absl::StrCat(guard.holds ? "(" : "!(", guard.condition, ")");
}

absl::StatusOr<std::vector<Rule>> RulesOf(const ReleaseTable &table,
                                          std::string_view function) {
  std::vector<Rule> rules;
  for (std::string_view row : table.rows) {
    if (absl::StartsWith(row, "rule ") && absl::StrContains(row, function)) {
      return InvalidArgumentErrorBuilder()
             << "a rule of a reply that a person read: " << row;
    }
    std::string_view rest = row;
    if (!absl::ConsumePrefix(&rest, function) ||
        !absl::StartsWith(rest, " reply#")) {
      continue;
    }
    ASSIGN_OR_RETURN(Rule rule, RuleOf(row));
    rules.push_back(std::move(rule));
  }
  return rules;
}

std::vector<std::string_view> Words(std::string_view condition) {
  return absl::StrSplit(
      condition, absl::ByAnyChar(" ()!<=|&,*'"), [](std::string_view word) {
        word = absl::StripPrefix(word, "-");
        return !word.empty() &&
               absl::ascii_isalpha(static_cast<unsigned char>(word.front()));
      });
}

absl::Status HasOnly(std::span<const std::string_view> known,
                     std::span<const Guard> guards, const Rule &rule) {
  for (const Guard &guard : guards) {
    for (std::string_view word : Words(guard.condition)) {
      if (!absl::c_linear_search(known, word)) {
        return InvalidArgumentErrorBuilder()
               << "a rule of a reply the proof was not written for, by `"
               << word << "`: " << rule.row;
      }
    }
  }
  return absl::OkStatus();
}

}  // namespace dcfs
