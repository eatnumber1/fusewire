// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "proofs/reply_rules_text.h"

#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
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

namespace dcfs {
namespace {

// The write of an answer.
constexpr std::string_view kWrite = "fs/fuse/dev.c:fuse_dev_do_write";
// A row of the function: `if `C`, which is `D` where W | then ...`.
struct Rule {
  // With what its macros stand for, where the row says that.
  std::string_view condition;
  std::string_view where;  // empty where the row says none
  std::string_view ends;   // from its `then` on, but for whose answer it is

  auto operator<=>(const Rule &other) const = default;
};

// Each says too that the request's `end` may refuse once the write has taken
// the answer: the proof is of the write alone, and harness_reply.cc says that.
constexpr std::string_view kRefusal =
    "then returns -EINVAL | else goes on, and what fuse_args.end calls may "
    "refuse too";
constexpr std::string_view kIsGone =
    "then returns -ENOENT | else goes on, and what fuse_args.end calls may "
    "refuse too";
// Where a condition is of a notification, which is no answer; of any answer;
// and of one that is not to an INTERRUPT.
constexpr std::string_view kOfNotifications = "`!oh.unique`";
constexpr std::string_view kOfAnswers = "not `!oh.unique`";
constexpr std::string_view kOfRequests =
    "not `!oh.unique`, not `oh.unique & FUSE_INT_REQ_BIT`, which is "
    "`oh.unique & (1ULL << 0)`";
// The rows of the function that are not in the generated header, each of which
// a kernel has once. A row that is neither one of these, to the letter, nor a
// refusal of what the header says asks to be looked at.
constexpr auto kOthers = std::to_array<Rule>({
    // Whether the connection is still there, and whether the unique is that of
    // a request: harness_reply.cc names the unique among what it trusts.
    {.condition = "!fpq->connected",
     .where = kOfRequests,
     .ends = "then returns -ENOENT, and what fuse_args.end calls may refuse "
             "too | else goes on, and what fuse_args.end calls may refuse "
             "too"},
    {.condition = "!req", .where = kOfAnswers, .ends = kIsGone},
    {.condition = "fpq->connected",
     .where = kOfAnswers,
     .ends = "then goes on, and what fuse_args.end calls may refuse too | else "
             "returns -ENOENT"},
    // Of an answer with an error, that it is the header alone: harness_reply.cc
    // holds that by a type.
    {.condition = "nbytes != sizeof(oh)",
     .where = "`oh.error`, not `!oh.unique`, not `oh.unique & "
              "FUSE_INT_REQ_BIT`, which is `oh.unique & (1ULL << 0)`",
     .ends = "then returns -EINVAL or -ENOENT, and what fuse_args.end calls "
             "may refuse too | else goes on, and what fuse_args.end calls may "
             "refuse too"},
    // Of the answers to an INTERRUPT alone. fusewire answers none
    // (AwaitsReply).
    {.condition = "nbytes != sizeof(struct fuse_out_header)",
     .where = "`oh.unique & FUSE_INT_REQ_BIT`, which is `oh.unique & "
              "(1ULL << 0)`, not `!oh.unique`",
     .ends = kRefusal},
    // What an answer with an error comes to: the rows above, or that it is
    // taken.
    {.condition = "oh.error",
     .where = kOfRequests,
     .ends = "then returns -EINVAL or -ENOENT or 0 or goes on, and what "
             "fuse_args.end calls may refuse too | else goes on, and what "
             "fuse_args.end calls may refuse too"},
});

// What `rest` has before the first `end`, which are both taken from it.
std::string_view TakeTo(std::string_view end, std::string_view &rest) {
  std::pair<std::string_view, std::string_view> parts =
      absl::StrSplit(rest, absl::MaxSplits(end, 1));
  rest = parts.second;
  return parts.first;
}

absl::StatusOr<Rule> RuleOf(std::string_view row) {
  std::string_view rest = row;
  std::string_view before = TakeTo("`", rest);
  Rule rule;
  rule.condition = TakeTo("`", rest);
  if (absl::ConsumePrefix(&rest, ", which is `")) {
    rule.condition = TakeTo("`", rest);
  }
  if (absl::ConsumePrefix(&rest, " where ")) {
    rule.where = TakeTo(" | ", rest);
  } else if (!absl::ConsumePrefix(&rest, " | ")) {
    rest = "";
  }
  if (!absl::EndsWith(before, " if ") || absl::EndsWith(before, " holds if ") ||
      !absl::StartsWith(rest, "then ")) {
    return InvalidArgumentErrorBuilder()
           << "a rule of an answer's write this cannot read: " << row;
  }
  rule.ends = TakeTo(" | for=", rest);
  return rule;
}

// What the table says of the write of an answer, for one kernel.
struct KernelRules {
  std::vector<std::string_view> conditions;  // of every answer
  absl::btree_multiset<Rule> others;         // which of kOthers
};
using Kernels = absl::btree_map<std::string_view, KernelRules>;

absl::Status AddRow(std::string_view row, Kernels &kernels) {
  std::vector<std::string_view> words =
      absl::StrSplit(row, ' ', absl::SkipEmpty());
  constexpr size_t kFewestWords = 3;  // KERNEL op VALUE, KERNEL rule NAME, ...
  if (absl::StartsWith(row, "#") || words.size() < kFewestWords) {
    return absl::OkStatus();
  }
  if (words[1] == "op") kernels.try_emplace(words[0]);
  if (words[1] == kWrite && absl::StartsWith(words[2], "reply#")) {
    ASSIGN_OR_RETURN(Rule rule, RuleOf(row));
    KernelRules &rules = kernels[words[0]];
    bool of_all = rule.where.empty() || rule.where == kOfAnswers;
    if (absl::c_linear_search(kOthers, rule)) {
      rules.others.insert(rule);
    } else if (of_all && rule.ends == kRefusal) {
      rules.conditions.push_back(rule.condition);
    } else if (rule.where != kOfNotifications) {
      return InvalidArgumentErrorBuilder()
             << "a rule of an answer's write the proof was not written for: "
             << row;
    }
  }
  if (words[1] == "rule" && absl::c_linear_search(words, kWrite)) {
    return InvalidArgumentErrorBuilder()
           << "a rule of an answer's write that a person read: " << row;
  }
  return absl::OkStatus();
}

}  // namespace

absl::StatusOr<std::string> ReplyRulesHeader(std::string_view table) {
  Kernels kernels;
  for (std::string_view row : absl::StrSplit(table, '\n')) {
    RETURN_IF_ERROR(AddRow(row, kernels));
  }
  if (kernels.empty()) {
    return InvalidArgumentErrorBuilder() << "the table has no kernel";
  }
  absl::btree_set<std::string_view> conditions;
  for (const auto &[kernel, rules] : kernels) {
    if (rules.conditions.empty()) {
      return InvalidArgumentErrorBuilder()
             << kernel << " has no condition of an answer's write";
    }
    if (!absl::c_equal(rules.others, kOthers)) {
      return InvalidArgumentErrorBuilder()
             << kernel << " has not each condition once that the proof leaves "
             << "out, but: "
             << absl::StrJoin(
                    rules.others, ", ",
                    [](std::string *absl_nonnull out, const Rule &rule) {
                      absl::StrAppend(out, "`", rule.condition, "`");
                    });
    }
    conditions.insert(rules.conditions.begin(), rules.conditions.end());
  }
  return absl::StrCat(
      "// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0\n"
      "// Generated by table_header_gen from kernel/extract/table.txt: do "
      "not edit.\n#ifndef PROOFS_REPLY_RULES_H_\n"
      "#define PROOFS_REPLY_RULES_H_\n\n#include <linux/fuse.h>\n\n"
      "#include <array>\n#include <cstddef>\n\nnamespace dcfs {\n\n",
      "// Whether each condition of fs/fuse/dev.c:fuse_dev_do_write that "
      "refuses an\n// answer holds, for the header `oh` of an answer of "
      "`nbytes` bytes.\ninline std::array<bool, ",
      conditions.size(),
      "> WriteRefusals(\n    const struct fuse_out_header &oh, size_t nbytes) "
      "{\n  return {{\n      ",
      absl::StrJoin(conditions, ",\n      "), ",\n  }};\n}\n",
      R"(
}  // namespace dcfs

#endif  // PROOFS_REPLY_RULES_H_
)");
}

}  // namespace dcfs
