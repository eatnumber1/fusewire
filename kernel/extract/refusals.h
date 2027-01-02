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
#include "clang/AST/ASTContext.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"

namespace dcfs {

// A side of an `if` or a `?:`, or a way of a `switch`, that refuses.
struct RefusingSide {
  const clang::Stmt *absl_nonnull branch;
  // Which of those of its block, as NextOf has them: 0 is where it holds.
  unsigned edge;
  // Whether it is that one alone: where the condition has parts, with && or ||,
  // another of which leads to the same place too, that one is not it.
  bool alone;
};

// What the paths of a function may refuse by.
struct Refusals {
  // The errors that it returns of itself; and the numbers that are none, when
  // there are several, or something in `gives`: one of them may say no.
  absl::btree_set<int64_t> returns = {};
  // What else it returns that may be an error: `what G returns`, or the
  // expression as it is written.
  absl::btree_set<std::string> gives = {};
  // How the source writes each -1 of `returns`: `-EPERM`, or `-1`.
  absl::btree_set<std::string> ones = {};
  // What it stores that may be an error, by the field, or as it is written:
  // what `gives` and `returns` have.
  absl::btree_map<std::string, absl::btree_set<std::string>> stores = {};
  // What it stores so with a whole struct, a text for each field: `error` of
  // `oh` in fuse_out_header.error, what each path asked of it before, and who
  // is given it after that.
  absl::btree_set<std::string> wholes = {};
  // The conditions that `wholes` has.
  std::vector<const clang::Expr *> asked = {};
  // What it may do to refuse but return.
  Marks does = {};
};

// Those of the paths of `f`, whose Paths are `paths`, that take none of `but`.
// Too many rather than too few: a path may be one that no kernel takes. What is
// not said has a line of its own in row_gaps.txt.
Refusals RefusalsBut(const FuseFunction &f, const Paths &paths,
                     std::span<const RefusingSide> but);

// ` | else returns A or B | else gives C`, and what `refusals` has more; empty
// for none.
std::string ElseText(const Refusals &refusals, const ErrorNames &errors);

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
  // How the source writes each -1 of `returns`: `-EPERM`, or `-1`.
  absl::btree_set<std::string> ones = {};
};

// ` | if `X` | returns A or B`; of an asm goto nobody says which way it is.
std::string SideText(const GivenUp &side, const clang::ASTContext &context,
                     const ErrorNames &errors);
// Adds the constants that it names.
void AddSideValues(const GivenUp &side, const clang::ASTContext &context,
                   Values &values);

// Each such side of `f`, whose Paths are `paths`, that a path may take before
// it came to any of `steps`. A path that ends and came to none took one of
// them, if any path comes to one: too many rather than too few.
std::vector<GivenUp> GivenUpBefore(
    const FuseFunction &f, const Paths &paths,
    const absl::flat_hash_set<const clang::Stmt *> &steps);

// What a function returns an error by, whatever it asks.
struct Errors {
  // The sides of its conditions where each path returns one, while a path by
  // another side of the same need not; and each as RefusalsBut takes it.
  std::vector<GivenUp> sides = {};
  std::vector<RefusingSide> but = {};
  // Whether a path may return one at all.
  bool may = false;
};

// Those of `f`, whose Paths are `paths`. An error is a number below 0, or a
// value that the path asked whether it is one, or is not 0, and it was. That a
// pointer is not 0 does not make it one.
Errors ErrorSidesOf(const FuseFunction &f, const Paths &paths);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_REFUSALS_H_
