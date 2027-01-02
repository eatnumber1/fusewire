// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a function of fs/fuse refuses by but the conditions that have a `reply`
// row (replies.h): the paths that are left without the refusing sides of those.
// Where none of them refuses, no other condition of the function does.
#ifndef KERNEL_EXTRACT_REFUSALS_H_
#define KERNEL_EXTRACT_REFUSALS_H_

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_set.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"

namespace dcfs {

// A side of an `if` or a `?:`, or a way of a `switch`, that refuses.
struct RefusingSide {
  const clang::Stmt *absl_nonnull branch;
  // Which of those of its block, as NextOf has them: 0 is where it holds.
  unsigned edge;
};

// What the paths of a function may refuse by.
struct Refusals {
  // The errors that it returns of itself; and the numbers that are none, when
  // there are several, or something in `gives`: one of them may say no.
  absl::btree_set<int64_t> returns = {};
  // What else it returns that may be an error: `what G returns`, or the
  // expression as it is written.
  absl::btree_set<std::string> gives = {};
  // What it stores that may be an error, by the field, or as it is written:
  // what `gives` and `returns` have.
  absl::btree_map<std::string, absl::btree_set<std::string>> stores = {};
  // What it may do to refuse but return.
  Marks does = {};
};

// Those of the paths of `f`, whose Paths are `paths`, that take none of `but`.
// Too many rather than too few: a path may be one that no kernel takes. What is
// not said has a line of its own in row_gaps.txt.
Refusals RefusalsBut(const FuseFunction &f, const Paths &paths,
                     std::span<const RefusingSide> but);

// A side of a condition where a path that might have come to one of some steps
// no more can, and what the function returns then.
struct GivenUp {
  // The condition, or the last part of it that is asked; null where Clang has
  // none, as for an `asm goto`. Of a `switch`: what it is on.
  const clang::Expr *absl_nullable asks = nullptr;
  bool holds = false;  // of anything but a `switch`
  bool is_switch = false;
  // Of a `switch`: the case, or null for what no case is.
  const clang::CaseStmt *absl_nullable of = nullptr;
  absl::btree_set<int64_t> returns = {};
  // What else: `what G returns`, or the expression as it is written.
  absl::btree_set<std::string> gives = {};
};

// Each such side of `f`, whose Paths are `paths`, that a path may take before
// it came to any of `steps`. A path that ends and came to none took one of
// them, if any path comes to one: too many rather than too few.
std::vector<GivenUp> GivenUpBefore(
    const FuseFunction &f, const Paths &paths,
    const absl::flat_hash_set<const clang::Stmt *> &steps);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_REFUSALS_H_
