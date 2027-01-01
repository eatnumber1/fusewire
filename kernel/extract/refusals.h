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

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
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
  // there are several: one of them may say no.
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

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_REFUSALS_H_
