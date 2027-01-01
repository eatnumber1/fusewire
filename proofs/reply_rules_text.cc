// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "proofs/reply_rules_text.h"

#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "bedrock/status.h"
#include "kernel/extract/releases.h"
#include "proofs/reply_rows.h"

namespace dcfs {
namespace {

// The write of an answer.
constexpr std::string_view kWrite = "fs/fuse/dev.c:fuse_dev_do_write";
// Where a condition is of a notification, which is no answer.
constexpr std::string_view kOfNotifications = "!oh.unique";
// A row says that the request's `end` may refuse once the write has taken the
// answer. The proof is of the write alone, and harness_reply.cc says that.
constexpr std::string_view kEndMayRefuse =
    "what fuse_args.end calls may refuse too";
constexpr std::string_view kUnique = "oh.unique";
// The words of a condition that the generated function has a meaning for:
// those of the answer, and those of what the kernel has, which are its
// WriteState.
constexpr auto kWords = std::to_array<std::string_view>(
    {"oh", "oh.len", "oh.error", kUnique, "nbytes", "sizeof", "struct",
     "fuse_out_header", "fpq->connected", "req"});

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
  RETURN_IF_ERROR(HasOnly(kWords, all, rule));
  kernel.refusals.insert(where);
  return absl::OkStatus();
}

absl::StatusOr<Kernel> KernelOf(const ReleaseTable &table) {
  ASSIGN_OR_RETURN(std::vector<Rule> rules, RulesOf(table, kWrite));
  Kernel kernel;
  for (const Rule &rule : rules) {
    std::string_view then = rule.then.also;
    std::string_view otherwise = rule.otherwise.also;
    if ((!then.empty() && then != kEndMayRefuse) ||
        (!otherwise.empty() && otherwise != kEndMayRefuse) ||
        (then.empty() && otherwise.empty())) {
      return InvalidArgumentErrorBuilder()
             << "a rule of an answer's write that says something else of the "
             << "request's `end`: " << rule.row;
    }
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
