// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/end_steady.h"

#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/kernel_functions.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::BinaryOperator;
using clang::CastExpr;
using clang::QualType;
using clang::Stmt;

constexpr std::string_view kStruct =
    kSteadyField.substr(0, kSteadyField.find('.'));

// Whether a struct of `type` has one of kSteadyField in it.
bool HasSteady(QualType type) {
  if (type->isPointerType() || !type.getCanonicalType()->isRecordType()) {
    return false;
  }
  return LeadsToSteady(type) ||
         absl::c_any_of(RecordOf(type)->fields(),
                        [](const clang::FieldDecl *absl_nonnull field) {
                          return IsRecord(field->getType(), kStruct);
                        });
}

// What the uses of one function are looked at with.
struct Uses {
  const FuseProgram &prog;
  const ParentCollector &parents;
};

bool IsLoadedOrStored(const clang::MemberExpr &member, const Uses &uses) {
  const Stmt *user = uses.parents.parent.at(&member);
  while (llvm::isa<clang::ParenExpr>(user)) {
    user = uses.parents.parent.at(user);
  }
  if (const auto *cast = llvm::dyn_cast<CastExpr>(user)) {
    return cast->getCastKind() == clang::CK_LValueToRValue;
  }
  const auto *assign = llvm::dyn_cast<BinaryOperator>(user);
  return assign != nullptr && assign->getOpcode() == clang::BO_Assign &&
         assign->getLHS()->IgnoreParens() == &member;
}

// Whether `cast`, of a pointer to the struct, gives its bytes to nobody.
bool IsHarmless(const CastExpr &cast, const Uses &uses) {
  QualType to = cast.getType();
  if (!to->isPointerType()) {
    return to->isBooleanType() || to->isVoidType();
  }
  if (LeadsToSteady(to)) {
    return true;
  }
  const clang::FunctionDecl *callee =
      CalleeOf(ParentPast(&cast, uses.parents.parent));
  const KernelFunction *row =
      callee == nullptr ? nullptr : uses.prog.RowOf(*callee);
  return to->isVoidPointerType() && row != nullptr &&
         row->does != Handling::kWritesOver;
}

bool IsSteadyIn(const Stmt *absl_nonnull s, const Uses &uses) {
  if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(s)) {
    return NameOfField(FieldOf(member)) != kSteadyField ||
           IsLoadedOrStored(*member, uses);
  }
  if (const auto *cast = llvm::dyn_cast<CastExpr>(s)) {
    QualType from = cast->getSubExpr()->getType();
    return !HasSteady(cast->getType()) &&
           (!from->isPointerType() || !LeadsToSteady(from) ||
            IsHarmless(*cast, uses));
  }
  const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
  return assign == nullptr || !HasSteady(assign->getType());
}

constexpr std::string_view kUnfollowed = "what is not followed";

// Why what `call` does with the address of a part, its argument, is not shown;
// empty where it is.
std::string WhyNotKept(const clang::CallExpr &call, const FuseProgram &prog,
                       std::span<const KernelFunction> keeps_to_part) {
  const clang::FunctionDecl *callee = call.getDirectCallee();
  if (callee == nullptr || prog.Ours(callee) != nullptr) {
    return std::string(kUnfollowed);
  }
  const KernelFunction *row = prog.RowOf(*callee);
  if ((row != nullptr && row->does != Handling::kWritesOver) ||
      prog.OnlyReads(*callee) ||
      absl::c_any_of(keeps_to_part, [&](const KernelFunction &each) {
        return prog.IsDeclaredAs(*callee, each);
      })) {
    return "";
  }
  return absl::StrCat(NameOf(callee), " of ", prog.FileOf(callee), " as ",
                      callee->getType().getAsString());
}

// Whether `address` is of something in a struct of kStruct.
bool IsInSteady(const clang::Expr *absl_nonnull address) {
  const clang::Expr *at = AddressedBy(address);
  while (at != nullptr) {
    const clang::MemberExpr *member = MemberOf(at);
    if (member == nullptr) {
      return false;
    }
    if (OwnerOf(FieldOf(member)) == kStruct) {
      return true;
    }
    const clang::Expr *in = member->getBase()->IgnoreParenCasts();
    const clang::Expr *pointed = AddressedBy(in);
    at = pointed == nullptr ? in : pointed;
  }
  return false;
}

// The same of who has `s`, where that is the address of a part. Who names a
// part of it again, or what is there, writes that alone.
std::string WhyGivenAway(const Stmt *absl_nonnull s, const Uses &uses,
                         std::span<const KernelFunction> keeps_to_part) {
  const auto *e = llvm::dyn_cast<clang::Expr>(s);
  if (e == nullptr || e->IgnoreParenCasts() != e || !IsOfPart(e, uses.prog)) {
    return "";
  }
  const Stmt *user = uses.parents.parent.at(e);
  while (llvm::isa<CastExpr, clang::ParenExpr>(user) &&
         !llvm::cast<clang::Expr>(user)->getType()->isVoidType()) {
    user = uses.parents.parent.at(user);
  }
  if (const auto *call = llvm::dyn_cast<clang::CallExpr>(user)) {
    return WhyNotKept(*call, uses.prog, keeps_to_part);
  }
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(user);
  bool is_kept =
      llvm::isa<clang::MemberExpr, CastExpr>(user) ||
      (unary != nullptr && unary->getOpcode() == clang::UO_Deref) ||
      !llvm::isa<clang::Expr, clang::DeclStmt, clang::ReturnStmt>(user);
  return is_kept ? "" : std::string(kUnfollowed);
}

}  // namespace

bool IsOfPart(const clang::Expr *absl_nonnull e, const FuseProgram &prog) {
  // `e`, and what each call that only reads is given.
  std::vector<const clang::Expr *> work = {e};
  while (!work.empty()) {
    const clang::Expr *each = work.back()->IgnoreParenCasts();
    work.pop_back();
    const clang::FunctionDecl *callee = CalleeOf(each);
    if (callee != nullptr && each->getType()->isPointerType() &&
        prog.OnlyReads(*callee)) {
      absl::c_copy(llvm::cast<clang::CallExpr>(each)->arguments(),
                   std::back_inserter(work));
    } else if (IsInSteady(each)) {
      return true;
    }
  }
  return false;
}

absl::btree_set<std::pair<std::string, std::string>> PartsGivenAway(
    const FuseProgram &prog, std::span<const KernelFunction> keeps_to_part) {
  absl::btree_set<std::pair<std::string, std::string>> given;
  for (const auto &f : prog.functions()) {
    ParentCollector parents;
    parents.TraverseStmt(f->decl->getBody());
    for (const Stmt *s : f->stmts) {
      std::string why = WhyGivenAway(
          s, {.prog = prog, .parents = parents}, keeps_to_part);
      if (!why.empty()) {
        given.insert({f->where, absl::StrCat("gives a part of a ", kStruct,
                                             " to ", why)});
      }
    }
  }
  return given;
}

bool LeadsToSteady(QualType type) {
  const clang::RecordDecl *record =
      type.isNull() ? nullptr : RecordOf(type);
  return record != nullptr && RecordKey(record) == kStruct;
}

bool IsSteadyByItsUses(const FuseProgram &prog) {
  return absl::c_all_of(prog.functions(), [&](const auto &f) {
    ParentCollector parents;
    parents.TraverseStmt(f->decl->getBody());
    return absl::c_all_of(f->stmts, [&](const Stmt *absl_nonnull s) {
      return IsSteadyIn(s, {.prog = prog, .parents = parents});
    });
  });
}

}  // namespace dcfs
