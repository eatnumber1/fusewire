// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Where a function of fs/fuse stores a whole struct at once: a store in each of
// its fields, which has no name of any. What is known then of what a field is
// given, and who is given the struct after that.
#ifndef KERNEL_EXTRACT_WHOLE_STORES_H_
#define KERNEL_EXTRACT_WHOLE_STORES_H_

#include <optional>
#include <string>
#include <vector>

#include "absl/base/nullability.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"

namespace dcfs {

// A struct of fs/fuse or of its messages that `by` stores at once, but in a
// variable. What it has is what is at `from`, or what a call copies in where
// that is null; `what` says it.
struct Whole {
  const clang::Stmt *absl_nonnull by;
  const clang::Expr *absl_nonnull to;
  const clang::Expr *absl_nullable from;
  std::string what;
};

// What `s` stores so; none for anything else.
std::optional<Whole> WholeOf(const clang::Stmt &s,
                             const clang::ASTContext &context);

// What `f` asked of the `field` that it stores with `whole`, and what the
// answer was: each condition that every path to the store asked, with this
// answer, and after which no path may have changed what is stored. Too few
// rather than too many: one of a `switch`, and what is asked of a copy of the
// field, are not there.
std::vector<Paths::Side> AskedBefore(const FuseFunction &f, const Whole &whole,
                                     const clang::FieldDecl &field);

// A call that is given the address of the struct after it was stored.
struct GivenTo {
  const clang::CallExpr *absl_nonnull call;
  // Whether each path that stored it comes to the call, and gives it that
  // struct, or only one may.
  bool always;
};
std::vector<GivenTo> GivenAfter(const FuseFunction &f, const Whole &whole);

// Whether `f` may store its parameter `index` in `field`, as it was given it:
// not for one that it changes anywhere.
bool StoresParameter(const clang::FunctionDecl &f, unsigned index,
                     const clang::FieldDecl &field);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_WHOLE_STORES_H_
