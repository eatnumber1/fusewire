// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a claim (claims.h) says of a call whose answer the entry of a function
// does not say: what a copy from the daemon brings, and what a lookup finds. It
// stands for it as a variable of the claims' own, and a proof takes for granted
// of the function that is called that it answers so.
#ifndef KERNEL_EXTRACT_STAND_INS_H_
#define KERNEL_EXTRACT_STAND_INS_H_

#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Type.h"

namespace dcfs {

// `name` declared as a `type`.
std::string Declared(clang::QualType type, std::string name,
                     const clang::ASTContext &context);

// `bool NAME(PARAMETERS) { return VALUE; }`, and the declaration of it that the
// kernel's warnings ask for, on a line.
std::string Predicate(std::string_view name,
                      const std::vector<std::string> &parameters,
                      std::string_view value);

// The stand-ins that the claims of one row of `f` read.
class StandIns {
 public:
  explicit StandIns(const clang::FunctionDecl &f) : f_(f) {}

  // The call that `e` is, if it has a stand-in; else null.
  static const clang::CallExpr *absl_nullable CallIn(const clang::Expr &e);

  // What a call does for a claim.
  struct Answer {
    // What it returns; empty for nothing.
    std::string returned = {};
    // The variable that it fills, and with what; null for none.
    const clang::VarDecl *absl_nullable filled = nullptr;
    std::string with = {};
    // The variables that it may change to what is not known.
    std::vector<const clang::VarDecl *> changed = {};
  };
  // Why a claim can't say what `call`, of CallIn, brings; empty if it can.
  std::string_view WhyNot(const clang::CallExpr &call) const;
  // Whether a proof takes for granted what each call of the function that
  // `call`, of CallIn, calls answers: that is not so of one that WhyNot is for.
  bool Says(const clang::CallExpr &call) const;
  // Goes past `call`, of which WhyNot is empty.
  Answer Call(const clang::CallExpr &call);

  // The C that the claims read: a line for each, in an order that compiles.
  // `name` is that of the row.
  std::vector<std::string> Code(std::string_view name) const;
  // What a proof takes for granted, for the line of a claim; empty for nothing.
  std::string Granted(std::string_view name) const;

 private:
  Answer Copy(const clang::CallExpr &call);
  Answer Find(const clang::CallExpr &call);

  const clang::FunctionDecl &f_;
  std::vector<std::string> code_;
  absl::btree_set<std::string> trusted_;
  // The names of the variables that stand for something.
  std::vector<std::string> globals_;
};

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_STAND_INS_H_
