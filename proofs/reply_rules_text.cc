// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "proofs/reply_rules_text.h"

#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

// The write of an answer.
constexpr std::string_view kWrite = "fs/fuse/dev.c:fuse_dev_do_write";
// Where a condition is of a notification, which is no answer.
constexpr std::string_view kOfNotifications = "!oh.unique";
// A row says that the request's `end` may refuse once the write has taken the
// answer. The proof is of the write alone, and harness_reply.cc says that.
constexpr std::string_view kEndMayRefuse =
    ", and what fuse_args.end calls may refuse too";
constexpr std::string_view kUnique = "oh.unique";
// The words of a condition that the generated function has a meaning for:
// those of the answer, and those of what the kernel has, which are its
// WriteState.
constexpr auto kWords = std::to_array<std::string_view>(
    {"oh", "oh.len", "oh.error", kUnique, "nbytes", "sizeof", "struct",
     "fuse_out_header", "fpq->connected", "req"});

// A condition, with what its macros stand for, and whether it holds.
struct Guard {
  std::string_view condition;
  bool holds = true;

  bool operator==(const Guard &other) const = default;
};

// What the write comes to on one side of a condition.
struct Side {
  std::vector<std::string_view> errors;
  bool may_go_on = false;  // or returns 0
};

// `if `C`, which is `D` where W | then ... | else ...`.
struct Rule {
  std::string_view condition;
  std::vector<Guard> where;
  Side then;
  Side otherwise;
  std::string_view row;
};

// The words of `condition`, but for its numbers and operators.
std::vector<std::string_view> Words(std::string_view condition) {
  return absl::StrSplit(
      condition, absl::ByAnyChar(" ()!<=|&"), [](std::string_view word) {
        word = absl::StripPrefix(word, "-");
        return !word.empty() &&
               absl::ascii_isalpha(static_cast<unsigned char>(word.front()));
      });
}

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
         << "a rule of an answer's write this cannot read: " << row;
}

absl::StatusOr<Side> SideOf(std::string_view text, std::string_view row) {
  Side side;
  for (std::string_view end : absl::StrSplit(text, " or ")) {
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
  bool then_says = absl::ConsumeSuffix(&then, kEndMayRefuse);
  bool otherwise_says = absl::ConsumeSuffix(&otherwise, kEndMayRefuse);
  if (!then_says && !otherwise_says) return CannotRead(row);
  ASSIGN_OR_RETURN(rule.then, SideOf(then, row));
  ASSIGN_OR_RETURN(rule.otherwise, SideOf(otherwise, row));
  return rule;
}

// The rows of the write of an answer, for the kernels of `table`.
absl::StatusOr<std::vector<Rule>> RulesOf(const ReleaseTable &table) {
  std::vector<Rule> rules;
  for (std::string_view row : table.rows) {
    if (absl::StartsWith(row, "rule ") && absl::StrContains(row, kWrite)) {
      return InvalidArgumentErrorBuilder()
             << "a rule of an answer's write that a person read: " << row;
    }
    std::string_view rest = row;
    if (!absl::ConsumePrefix(&rest, kWrite) ||
        !absl::StartsWith(rest, " reply#")) {
      continue;
    }
    ASSIGN_OR_RETURN(Rule rule, RuleOf(row));
    rules.push_back(std::move(rule));
  }
  return rules;
}

// Whether a row of `rules` refuses with `error` where `guard` is as it says.
bool IsSaidWhere(const std::vector<Rule> &rules, const Guard &guard,
                 std::string_view error) {
  return absl::c_any_of(rules, [&](const Rule &rule) {
    return absl::c_linear_search(rule.where, guard) &&
           (absl::c_linear_search(rule.then.errors, error) ||
            absl::c_linear_search(rule.otherwise.errors, error));
  });
}

// What one kernel says, as C++.
struct Kernel {
  absl::btree_set<std::string> refusals;
  // Each place where it returns an error, and what it comes to there.
  absl::btree_multiset<std::string> ends;
  // At which the unique is of something else than a request.
  absl::btree_set<std::string> no_requests;
};

std::string Text(const Guard &guard) {
  return absl::StrCat(guard.holds ? "(" : "!(", guard.condition, ")");
}

// Adds the refusal on the side of `rule` where its condition is `holds`. A side
// that may also go on is no refusal of its own: other rows must say when.
absl::Status AddSide(const std::vector<Rule> &rules, const Rule &rule,
                     bool holds, Kernel &kernel) {
  const Side &side = holds ? rule.then : rule.otherwise;
  Guard guard = {.condition = rule.condition, .holds = holds};
  if (side.errors.empty()) return absl::OkStatus();
  std::vector<Guard> all = rule.where;
  all.push_back(guard);
  std::string where = absl::StrJoin(
      all, " && ", [](std::string *absl_nonnull out, const Guard &each) {
        absl::StrAppend(out, Text(each));
      });
  kernel.ends.insert(absl::StrCat(where, " | ",
                                  absl::StrJoin(side.errors, " or "),
                                  side.may_go_on ? " at times" : ""));
  if (side.may_go_on) {
    for (std::string_view error : side.errors) {
      if (!IsSaidWhere(rules, guard, error)) {
        return InvalidArgumentErrorBuilder()
               << "no row says when it returns " << error << ": " << rule.row;
      }
    }
    return absl::OkStatus();
  }
  for (const Guard &each : all) {
    for (std::string_view word : Words(each.condition)) {
      if (!absl::c_linear_search(kWords, word)) {
        return InvalidArgumentErrorBuilder()
               << "a rule of an answer's write the proof was not written for, "
               << "by `" << word << "`: " << rule.row;
      }
    }
  }
  kernel.refusals.insert(where);
  return absl::OkStatus();
}

absl::StatusOr<Kernel> KernelOf(const ReleaseTable &table) {
  ASSIGN_OR_RETURN(std::vector<Rule> rules, RulesOf(table));
  Kernel kernel;
  for (const Rule &rule : rules) {
    for (const Guard &guard : rule.where) {
      // A row of a request's answer stands where this does not hold.
      if (absl::c_all_of(Words(guard.condition), [](std::string_view word) {
            return word == kUnique;
          })) {
        kernel.no_requests.insert(
            Text({.condition = guard.condition, .holds = true}));
      }
    }
    if (absl::c_linear_search(rule.where,
                              Guard{.condition = kOfNotifications})) {
      continue;
    }
    RETURN_IF_ERROR(AddSide(rules, rule, true, kernel));
    RETURN_IF_ERROR(AddSide(rules, rule, false, kernel));
  }
  if (kernel.refusals.empty()) {
    return InvalidArgumentErrorBuilder()
           << Name(table.releases.front()) << " refuses no answer";
  }
  return kernel;
}

}  // namespace

absl::StatusOr<std::vector<std::string>> RefusalsByRelease(
    std::string_view file) {
  ASSIGN_OR_RETURN(std::vector<ReleaseTable> tables, SplitTables(file));
  for (ReleaseTable &table : tables) {
    ASSIGN_OR_RETURN(Kernel kernel, KernelOf(table));
    table.rows.assign(kernel.ends.begin(), kernel.ends.end());
  }
  ASSIGN_OR_RETURN(std::string merged, MergeTables(tables));
  // A new release that refuses what those before it do changes nothing.
  return absl::StrSplit(merged, '\n', [](std::string_view line) {
    return !line.empty() && !absl::StartsWith(line, "releases ");
  });
}

absl::StatusOr<std::string> ReplyRulesHeader(std::string_view file) {
  ASSIGN_OR_RETURN(std::vector<ReleaseTable> tables, SplitTables(file));
  if (tables.empty()) {
    return InvalidArgumentErrorBuilder() << "the table has no kernel";
  }
  absl::btree_set<std::string> refusals;
  absl::btree_set<std::string> no_requests;
  for (const ReleaseTable &table : tables) {
    ASSIGN_OR_RETURN(Kernel kernel, KernelOf(table));
    refusals.insert(kernel.refusals.begin(), kernel.refusals.end());
    no_requests.insert(
        absl::StrCat("(", absl::StrJoin(kernel.no_requests, " || "),
                     kernel.no_requests.empty() ? "false)" : ")"));
  }
  return absl::StrCat(
      R"(// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Generated by table_header_gen from kernel/extract/table.txt: do not edit.
#ifndef PROOFS_REPLY_RULES_H_
#define PROOFS_REPLY_RULES_H_

#include <linux/fuse.h>

#include <array>
#include <cstddef>

namespace dcfs {

// What the kernel has as an answer is written to it.
struct WriteState {
  bool connected;    // the connection is not aborted
  bool has_request;  // one with the answer's unique waits for it
};

// Each condition at which one or more kernels refuse an answer
// (fs/fuse/dev.c:fuse_dev_do_write), for its header `oh` and its `nbytes`.
inline std::array<bool, )",
      refusals.size(), R"(> WriteRefusalsOfAnyKernel(
    const struct fuse_out_header &oh, size_t nbytes, const WriteState &state) {
  [[maybe_unused]] const WriteState *fpq = &state;
  [[maybe_unused]] bool req = state.has_request;
  return {{
      )",
      absl::StrJoin(refusals, ",\n      "), R"(,
  }};
}

// Whether each kernel takes the unique for that of something else than a
// request: of a notification, or of an INTERRUPT.
inline bool IsOfNoRequestToEveryKernel(const struct fuse_out_header &oh) {
  return )",
      absl::StrJoin(no_requests, " &&\n         "), R"(;
}

}  // namespace dcfs

#endif  // PROOFS_REPLY_RULES_H_
)");
}

}  // namespace dcfs
