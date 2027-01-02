// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/stores.h"

#include <iterator>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/strings/match.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/program.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::Expr;
using clang::Stmt;
using clang::VarDecl;

// What `at` is an element of, or is made of by `*`, `&` or a sum with a
// pointer; null for anything else. `through` is set when a pointer leads to
// `at`.
const Expr *absl_nullable Inside(const Expr *absl_nonnull at, bool &through) {
  if (const auto *element = llvm::dyn_cast<clang::ArraySubscriptExpr>(at)) {
    through = true;
    return element->getBase();
  }
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(at);
  if (unary != nullptr && (unary->getOpcode() == clang::UO_Deref ||
                           unary->getOpcode() == clang::UO_AddrOf ||
                           unary->isIncrementDecrementOp())) {
    through |= unary->getOpcode() == clang::UO_Deref;
    return unary->getSubExpr();
  }
  const auto *sum = llvm::dyn_cast<clang::BinaryOperator>(at);
  if (sum != nullptr && sum->isAdditiveOp() &&
      sum->getType()->isPointerType()) {
    return sum->getLHS()->getType()->isPointerType() ? sum->getLHS()
                                                     : sum->getRHS();
  }
  return nullptr;
}

// X, where `var` is made with `&X`; null for anything else.
const Expr *absl_nullable MadeWithAddressOf(const VarDecl &var) {
  const auto *address = llvm::dyn_cast_or_null<clang::UnaryOperator>(
      var.hasInit() ? var.getInit()->IgnoreParenCasts() : nullptr);
  return address != nullptr && address->getOpcode() == clang::UO_AddrOf
             ? address->getSubExpr()
             : nullptr;
}

}  // namespace

const Expr *absl_nonnull SeenThrough(const Expr *absl_nonnull e) {
  for (;;) {
    e = e->IgnoreParenCasts();
    const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(e);
    const auto *comma = llvm::dyn_cast<clang::BinaryOperator>(e);
    if (const auto *block = llvm::dyn_cast<clang::StmtExpr>(e)) {
      const auto *last =
          llvm::dyn_cast_or_null<Expr>(block->getSubStmt()->body_back());
      if (last == nullptr) {
        return e;
      }
      e = last;
    } else if (comma != nullptr && comma->getOpcode() == clang::BO_Comma) {
      // C11 6.5.17p2: the value of a comma is the value of its right side.
      e = comma->getRHS();
    } else if (unary != nullptr && unary->getOpcode() == clang::UO_Deref) {
      const auto *address = llvm::dyn_cast<clang::UnaryOperator>(
          unary->getSubExpr()->IgnoreParenCasts());
      if (address == nullptr || address->getOpcode() != clang::UO_AddrOf) {
        return e;
      }
      e = address->getSubExpr();
    } else {
      return e;
    }
  }
}

Place PlaceOf(const Expr *absl_nonnull target) {
  Place place;
  const Expr *at = target;
  while (at != nullptr) {
    const Expr *bare = SeenThrough(at);
    if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(bare)) {
      place.field = FieldOf(member);
      return place;
    }
    const VarDecl *var = NamedVariable(bare);
    if (var == nullptr) {
      at = Inside(bare, place.through);
      continue;
    }
    at = place.through ? MadeWithAddressOf(*var) : nullptr;
    if (at == nullptr) {
      place.var = var;
    }
  }
  return place;
}

const clang::FieldDecl *absl_nullable FieldAt(const Expr *absl_nonnull target) {
  return PlaceOf(target).field;
}

Place StoredAt(const Stmt *absl_nonnull s) {
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s);
  if (assign != nullptr && assign->isAssignmentOp()) {
    return PlaceOf(assign->getLHS());
  }
  return unary != nullptr && unary->isIncrementDecrementOp()
             ? PlaceOf(unary->getSubExpr())
             : Place();
}

std::vector<Initial> InitialsOf(const Stmt *absl_nonnull s) {
  const auto *list = llvm::dyn_cast<clang::InitListExpr>(s);
  const clang::InitListExpr *whole = list == nullptr || list->isSemanticForm()
                                         ? list
                                         : list->getSemanticForm();
  const clang::RecordDecl *record =
      whole == nullptr ? nullptr : whole->getType()->getAsRecordDecl();
  if (record == nullptr) {
    return {};
  }
  std::vector<const clang::FieldDecl *> fields;
  if (const clang::FieldDecl *one = whole->getInitializedFieldInUnion()) {
    fields.push_back(one);
  } else {
    absl::c_copy_if(record->fields(), std::back_inserter(fields),
                    [](const clang::FieldDecl *absl_nonnull field) {
                      return !field->isUnnamedBitField();
                    });
  }
  std::vector<Initial> all;
  all.reserve(whole->getNumInits());
  for (unsigned i = 0; i < whole->getNumInits(); ++i) {
    all.push_back({.field = fields[i], .value = whole->getInit(i)});
  }
  return all;
}

std::vector<const clang::FieldDecl *> StoredBy(const Stmt *absl_nonnull s) {
  std::vector<const clang::FieldDecl *> fields;
  auto add = [&](const Expr *absl_nonnull target) {
    if (const clang::FieldDecl *field = FieldAt(target)) {
      fields.push_back(field);
    }
  };
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s);
  if (assign != nullptr && assign->isAssignmentOp()) {
    add(assign->getLHS());
  } else if (unary != nullptr && unary->isIncrementDecrementOp()) {
    add(unary->getSubExpr());
  } else if (const auto *assembly = llvm::dyn_cast<clang::GCCAsmStmt>(s)) {
    for (const Expr *output : assembly->outputs()) {
      add(output);
    }
  }
  return fields;
}

const clang::FieldDecl *absl_nullable ExchangedBy(const Stmt *absl_nonnull s,
                                                  const ASTContext &context) {
  const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s);
  const auto *pointer =
      declared == nullptr || !declared->isSingleDecl()
          ? nullptr
          : llvm::dyn_cast<VarDecl>(declared->getSingleDecl());
  if (pointer == nullptr || pointer->getName() != "__ai_ptr" ||
      !pointer->hasInit() ||
      !absl::StrContains(MacroAround(*s, context), "xchg")) {
    return nullptr;
  }
  const auto *address = llvm::dyn_cast<clang::UnaryOperator>(
      pointer->getInit()->IgnoreParenCasts());
  return address == nullptr || address->getOpcode() != clang::UO_AddrOf
             ? nullptr
             : FieldAt(address->getSubExpr());
}

std::vector<const clang::FieldDecl *> HandedOut(const Stmt *absl_nonnull s,
                                                const FuseProgram &program) {
  std::vector<const clang::FieldDecl *> fields;
  const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
  if (CalleeOf(s) == nullptr || program.Ours(CalleeOf(s)) != nullptr) {
    return fields;
  }
  for (const Expr *argument : call->arguments()) {
    const auto *address =
        llvm::dyn_cast<clang::UnaryOperator>(SeenThrough(argument));
    if (address == nullptr || address->getOpcode() != clang::UO_AddrOf ||
        argument->getType()->getPointeeType().isConstQualified()) {
      continue;
    }
    if (const clang::FieldDecl *field = FieldAt(address->getSubExpr())) {
      fields.push_back(field);
    }
  }
  return fields;
}

std::vector<const clang::FieldDecl *> ChangedBy(const Stmt *absl_nonnull s,
                                                const FuseFunction &f,
                                                const FuseProgram &program) {
  std::vector<const clang::FieldDecl *> fields = StoredBy(s);
  if (const clang::FieldDecl *field = ExchangedBy(s, f.decl->getASTContext())) {
    fields.push_back(field);
  }
  absl::c_move(HandedOut(s, program), std::back_inserter(fields));
  return fields;
}

}  // namespace dcfs
