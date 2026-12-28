// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// How the rows of a reply write what the kernel's source says, alike whatever
// architecture it is compiled for: what each architecture has a definition of
// its own of, as ENOSYS and PAGE_SIZE, is written by its name.
#ifndef KERNEL_EXTRACT_WRITTEN_H_
#define KERNEL_EXTRACT_WRITTEN_H_

#include <cstdint>
#include <span>
#include <string>

#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Expr.h"

namespace dcfs {

// What this architecture gives each name that WrittenAs and ErrorNames write in
// the place of what it stands for: a row of its own tells it.
using Values = absl::btree_map<std::string, std::string>;

// The names of the error numbers, which are not the same on each architecture:
// those that the units' own errno.h files define.
class ErrorNames {
 public:
  explicit ErrorNames(std::span<clang::ASTContext *const> units);

  // `n`, or the name of the error that it is: `-EIO`.
  std::string TextOf(int64_t n) const;

  // Adds to `values` the number of each error that a row of `rows` names.
  void AddNamed(const absl::btree_set<std::string> &rows, Values &values) const;

 private:
  absl::btree_map<int64_t, std::string> names_;
};

// Whether `e` is only a part of what one macro, not of FUSE's own, does, as the
// `if` in a WARN_ON. Each architecture and configuration has it another number
// of times.
bool IsInAnothersMacro(const clang::Expr &e, const clang::ASTContext &context);

// `e` as it is written, in backticks; and, where that has a macro, also with
// each as what it stands for, so that a constant that changes changes the row.
// Not for one with a statement in it, as min's, nor for what a macro that is
// not FUSE's own asks, as WARN_ON's `if`: the kernel has several of those.
std::string WrittenAs(const clang::Expr &e, const clang::ASTContext &context);

// `e`, a constant, as whoever reads it knows it: by the name of the macro that
// it is all of, FUSE's own too; else its number, where a macro has it, or as it
// is written.
std::string ConstantAs(const clang::Expr &e, const clang::ASTContext &context);

// Adds to `values` each name of a constant that `e` is written with.
void AddValues(const clang::Expr &e, const clang::ASTContext &context,
               Values &values);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_WRITTEN_H_
