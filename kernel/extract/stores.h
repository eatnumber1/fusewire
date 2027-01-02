// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a statement of fs/fuse stores in: which field, of whatever object, or
// which local. Each pass that asks who changes a field is to ask here, so that
// a form of a store is read by all of them or by none.
#ifndef KERNEL_EXTRACT_STORES_H_
#define KERNEL_EXTRACT_STORES_H_

#include <vector>

#include "absl/base/nullability.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/program.h"

namespace dcfs {

// What a store changes: a field of whatever object, or a local; neither for
// what is not read.
struct Place {
  const clang::FieldDecl *absl_nullable field = nullptr;
  const clang::VarDecl *absl_nullable var = nullptr;
  bool through = false;  // what the local points to, or an element of it
};

// A field, and what a list in braces that makes a struct gives it.
struct Initial {
  const clang::FieldDecl *absl_nonnull field;
  const clang::Expr *absl_nonnull value;
};

// The expression that the value of `e` is, past parentheses, casts, a statement
// in an expression, as READ_ONCE is, a comma, whose value is its right side,
// and an address that is read at once.
const clang::Expr *absl_nonnull SeenThrough(const clang::Expr *absl_nonnull e);

// Where a store to `target` goes: past the elements of an array, and past what
// a local that was made with an address points to, as in cmpxchg.
Place PlaceOf(const clang::Expr *absl_nonnull target);

// The field that a store to `target` goes to; null for none.
const clang::FieldDecl *absl_nullable FieldAt(
    const clang::Expr *absl_nonnull target);

// What `s` stores in, when it stores in one place.
Place StoredAt(const clang::Stmt *absl_nonnull s);

// What `s` gives each field, when it is a list in braces that makes a struct.
std::vector<Initial> InitialsOf(const clang::Stmt *absl_nonnull s);

// The fields that `s` itself stores in.
std::vector<const clang::FieldDecl *> StoredBy(
    const clang::Stmt *absl_nonnull s);

// The field that `s` is an exchange of: xchg, cmpxchg and their like declare a
// pointer to it (include/linux/atomic/atomic-instrumented.h), and then do what
// each architecture does, by assembly or by a function; null for none.
const clang::FieldDecl *absl_nullable ExchangedBy(
    const clang::Stmt *absl_nonnull s, const clang::ASTContext &context);

// The fields whose addresses `s`, a call, gives a function that is not of
// fs/fuse, and that may store there, as set_bit does.
std::vector<const clang::FieldDecl *> HandedOut(
    const clang::Stmt *absl_nonnull s, const FuseProgram &program);

// The fields that `s`, of `f`, may change: that it stores in, exchanges, or has
// another function change.
std::vector<const clang::FieldDecl *> ChangedBy(
    const clang::Stmt *absl_nonnull s, const FuseFunction &f,
    const FuseProgram &program);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_STORES_H_
