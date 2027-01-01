// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The `reply#` rows of kernel/extract/table.txt: what a function of the kernel
// asks of a reply, and what it comes to on each side.
#ifndef PROOFS_REPLY_ROWS_H_
#define PROOFS_REPLY_ROWS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// A condition, with what its macros stand for, and whether it holds.
struct Guard {
  std::string_view condition;
  bool holds = true;

  bool operator==(const Guard &other) const = default;
};

// `(C)` or `!(C)`.
std::string Text(const Guard &guard);

// What the function comes to on one side of a condition.
struct Side {
  std::vector<std::string_view> errors;
  bool may_go_on = false;  // or returns 0
  std::string_view also;   // what it says after `, and `
};

// `if `C`, which is `D` where W | then ... | else ...`.
struct Rule {
  std::string_view condition;
  std::vector<Guard> where;
  Side then;
  Side otherwise;
  std::string_view row;
};

// The rules of `function`, `FILE:FUNC`, in a table. They point into its rows.
// An error for a row this cannot read, and for one that a person read.
absl::StatusOr<std::vector<Rule>> RulesOf(const ReleaseTable &table,
                                          std::string_view function);

// The words of `condition`, but for its numbers and operators.
std::vector<std::string_view> Words(std::string_view condition);

// An error if a guard of `rule` has a word that is none of `known`.
absl::Status HasOnly(std::span<const std::string_view> known,
                     std::span<const Guard> guards, const Rule &rule);

}  // namespace dcfs

#endif  // PROOFS_REPLY_ROWS_H_
