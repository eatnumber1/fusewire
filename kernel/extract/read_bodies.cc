// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/read_bodies.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/Builtins.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using ::clang::BinaryOperator;
using ::clang::CallExpr;
using ::clang::CastExpr;
using ::clang::Expr;
using ::clang::FunctionDecl;
using ::clang::QualType;
using ::clang::Stmt;
using ::clang::UnaryOperator;
using ::clang::VarDecl;

// The parts of `s`, without those that it lacks.
std::vector<const Stmt *absl_nonnull> PartsOf(const Stmt *absl_nonnull s) {
  std::vector<const Stmt *absl_nonnull> parts;
  for (const Stmt *child : s->children()) {
    if (child != nullptr) {
      parts.push_back(child);
    }
  }
  return parts;
}

// The local that `s` is the name of.
const VarDecl *absl_nullable LocalNamedBy(const Stmt *absl_nonnull s) {
  const auto *e = llvm::dyn_cast<Expr>(s);
  const auto *ref =
      e == nullptr ? nullptr
                   : llvm::dyn_cast<clang::DeclRefExpr>(e->IgnoreParens());
  const auto *variable =
      ref == nullptr ? nullptr : llvm::dyn_cast<VarDecl>(ref->getDecl());
  return variable != nullptr && variable->hasLocalStorage() ? variable
                                                            : nullptr;
}

bool IsPointer(QualType type) {
  return type->isPointerType() || type->isArrayType();
}

// One body.
class Reader {
 public:
  Reader(ReadBodies &bodies, const FunctionDecl &f)
      : bodies_(bodies), f_(f) {}

  BodyUse Read() {
    for (const clang::ParmVarDecl *param : f_.parameters()) {
      if (IsPointer(param->getType())) {
        given_.insert(param);
      } else if (param->getType()->isRecordType()) {
        Refuse("is given a struct by value");
      }
    }
    // A local has a given address from anywhere in the body on, so a loop is
    // no matter.
    size_t before = 0;
    while (before != given_.size()) {
      before = given_.size();
      FindGiven(f_.getBody());
    }
    Check(f_.getBody());
    use_.is_known = use_.why_not.empty();
    return use_;
  }

 private:
  void Refuse(std::string_view why) {
    if (use_.why_not.empty()) {
      use_.why_not = absl::StrCat(std::string_view(f_.getName()), " ", why);
    }
  }

  // Whether `s` names a local that has an address that was given, or one that
  // was loaded through it.
  bool Names(const Stmt *absl_nonnull s) const {
    if (const VarDecl *variable = LocalNamedBy(s)) {
      return given_.contains(variable);
    }
    for (const Stmt *child : PartsOf(s)) {
      if (Names(child)) {
        return true;
      }
    }
    return false;
  }

  // Whether `e` may come to such an address.
  bool IsGiven(const Expr &e) const {
    return (IsPointer(e.getType()) || e.getType()->isRecordType()) &&
           Names(&e);
  }

  // Each local that `s` names may have such an address.
  void GiveLocals(const Stmt *absl_nonnull s) {
    if (const VarDecl *variable = LocalNamedBy(s);
        variable != nullptr && (IsPointer(variable->getType()) ||
                                variable->getType()->isRecordType())) {
      given_.insert(variable);
    }
    for (const Stmt *child : PartsOf(s)) {
      GiveLocals(child);
    }
  }

  void FindGiven(const Stmt *absl_nonnull s) {
    if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s)) {
      for (const clang::Decl *d : declared->decls()) {
        const auto *variable = llvm::dyn_cast<VarDecl>(d);
        if (variable != nullptr && variable->getInit() != nullptr &&
            IsGiven(*variable->getInit())) {
          given_.insert(variable);
        }
      }
    }
    if (const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
        assign != nullptr && assign->isAssignmentOp() &&
        IsGiven(*assign->getRHS())) {
      GiveLocals(assign->getLHS());
    }
    // Who has the address of a local may put anything in it.
    if (const auto *u = llvm::dyn_cast<UnaryOperator>(s);
        u != nullptr && u->getOpcode() == clang::UO_AddrOf &&
        (IsPointer(u->getSubExpr()->getType()) ||
         u->getSubExpr()->getType()->isRecordType())) {
      GiveLocals(u->getSubExpr());
    }
    for (const Stmt *child : PartsOf(s)) {
      FindGiven(child);
    }
  }

  void Check(const Stmt *absl_nonnull s) {
    if (llvm::isa<clang::UnaryExprOrTypeTraitExpr>(s)) {
      return;  // sizeof runs nothing
    }
    if (const auto *e = llvm::dyn_cast<Expr>(s)) {
      CheckExpr(*e);
    } else if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s)) {
      CheckDeclared(*declared);
    } else if (const auto *ret = llvm::dyn_cast<clang::ReturnStmt>(s)) {
      if (ret->getRetValue() != nullptr && IsGiven(*ret->getRetValue())) {
        Refuse("returns an address");
      }
    } else if (llvm::isa<clang::AsmStmt>(s)) {
      if (Names(s)) {
        Refuse("gives an address to assembly");
      }
    } else if (!llvm::isa<clang::CompoundStmt, clang::IfStmt, clang::DoStmt,
                          clang::WhileStmt, clang::ForStmt, clang::NullStmt,
                          clang::LabelStmt, clang::GotoStmt, clang::BreakStmt,
                          clang::ContinueStmt, clang::SwitchStmt,
                          clang::CaseStmt, clang::DefaultStmt,
                          clang::AttributedStmt>(s)) {
      Refuse(absl::StrCat("has a ", s->getStmtClassName()));
    }
    for (const Stmt *child : PartsOf(s)) {
      Check(child);
    }
  }

  void CheckDeclared(const clang::DeclStmt &declared) {
    for (const clang::Decl *d : declared.decls()) {
      const auto *variable = llvm::dyn_cast<VarDecl>(d);
      if (variable == nullptr) {
        continue;
      }
      if (variable->hasAttr<clang::CleanupAttr>()) {
        Refuse("has a local that is cleaned up");
      }
      if (variable->getInit() != nullptr &&
          !IsPointer(variable->getType()) && IsGiven(*variable->getInit())) {
        Refuse("copies a struct");
      }
    }
  }

  void CheckExpr(const Expr &e) {
    if (const auto *call = llvm::dyn_cast<CallExpr>(&e)) {
      CheckCall(*call);
    } else if (const auto *cast = llvm::dyn_cast<CastExpr>(&e)) {
      CheckCast(*cast);
    } else if (const auto *b = llvm::dyn_cast<BinaryOperator>(&e)) {
      CheckBinary(*b);
    } else if (const auto *u = llvm::dyn_cast<UnaryOperator>(&e)) {
      if (u->isIncrementDecrementOp() && IsGiven(*u->getSubExpr())) {
        Refuse("moves an address");
      }
    } else if (const auto *element =
                   llvm::dyn_cast<clang::ArraySubscriptExpr>(&e)) {
      if (IsGiven(*element->getBase())) {
        Refuse("moves an address");
      }
    } else if (!llvm::isa<clang::ParenExpr, clang::MemberExpr,
                          clang::DeclRefExpr, clang::ConstantExpr,
                          clang::IntegerLiteral, clang::CharacterLiteral,
                          clang::StringLiteral, clang::PredefinedExpr,
                          clang::ConditionalOperator, clang::StmtExpr,
                          clang::GenericSelectionExpr>(&e) &&
               Names(&e)) {
      Refuse(absl::StrCat("has an address in a ", e.getStmtClassName()));
    }
  }

  void CheckBinary(const BinaryOperator &b) {
    if (b.isAssignmentOp()) {
      if (b.getLHS()->getType()->isRecordType() &&
          (IsGiven(*b.getLHS()) || IsGiven(*b.getRHS()))) {
        Refuse("copies a struct");
      } else if (b.isCompoundAssignmentOp() && IsGiven(*b.getLHS())) {
        Refuse("moves an address");
      } else if (IsGiven(*b.getRHS()) && LocalNamedBy(b.getLHS()) == nullptr) {
        use_.does = Handling::kKeeps;
        if (!Names(b.getLHS())) {
          Refuse("keeps an address where none that is given leads");
        }
      }
    } else if (b.isAdditiveOp() &&
               (IsGiven(*b.getLHS()) || IsGiven(*b.getRHS()))) {
      Refuse("moves an address");
    }
  }

  void CheckCast(const CastExpr &cast) {
    const Expr &sub = *cast.getSubExpr();
    if (!IsGiven(sub)) {
      return;
    }
    switch (cast.getCastKind()) {
      case clang::CK_LValueToRValue:
        if (cast.getType()->isRecordType()) {
          Refuse("copies a struct");
        }
        return;
      case clang::CK_PointerToBoolean:
      case clang::CK_ToVoid:
      case clang::CK_ArrayToPointerDecay:
        return;
      case clang::CK_NoOp:
      case clang::CK_BitCast:
        // A cast may say `volatile`, as READ_ONCE does, and no other type.
        if (sub.getType().getCanonicalType().getUnqualifiedType() ==
                cast.getType().getCanonicalType().getUnqualifiedType() ||
            (sub.getType()->isPointerType() &&
             cast.getType()->isPointerType() &&
             sub.getType()->getPointeeType().getCanonicalType()
                     .getUnqualifiedType() ==
                 cast.getType()->getPointeeType().getCanonicalType()
                     .getUnqualifiedType())) {
          return;
        }
        break;
      default:
        break;
    }
    Refuse(absl::StrCat("makes ", cast.getType().getAsString(), " of a ",
                        sub.getType().getAsString()));
  }

  void CheckCall(const CallExpr &call) {
    bool is_given = false;
    for (const Expr *arg : call.arguments()) {
      is_given |= IsGiven(*arg);
    }
    if (!is_given) {
      return;  // it has no address of the object
    }
    const FunctionDecl *callee = call.getDirectCallee();
    if (callee == nullptr) {
      Refuse("gives an address to a function that has no name");
      return;
    }
    if (callee->getBuiltinID() == clang::Builtin::BI__builtin_constant_p) {
      return;  // runs nothing
    }
    const BodyUse use = bodies_.Of(*callee);
    if (!use.is_known) {
      Refuse(absl::StrCat("> ", use.why_not));
    } else if (use.does == Handling::kKeeps) {
      use_.does = Handling::kKeeps;
    }
  }

  ReadBodies &bodies_;
  const FunctionDecl &f_;
  absl::flat_hash_set<const VarDecl *> given_ = {};
  BodyUse use_ = {};
};

}  // namespace

BodyUse ReadBodies::Of(const FunctionDecl &f) {
  const FunctionDecl *body = f.getDefinition();
  const FunctionDecl *key = body == nullptr ? f.getCanonicalDecl() : body;
  std::string name(std::string_view(f.getName()));
  // One that comes back to itself is refused.
  auto [it, is_new] = uses_.try_emplace(
      key, BodyUse{.why_not = absl::StrCat(name, " calls itself")});
  if (!is_new) {
    return it->second;
  }
  BodyUse use;
  if (const KernelFunction *row = row_(f)) {
    use.is_known =
        row->does == Handling::kReads || row->does == Handling::kKeeps;
    use.does = row->does;
    use.why_not = use.is_known ? "" : absl::StrCat(name, " ", row->clause);
  } else if (body == nullptr || body->getBody() == nullptr) {
    use.why_not = absl::StrCat(name, " has no body here");
  } else if (body->hasAttr<clang::WeakAttr>() || body->isVariadic()) {
    use.why_not = absl::StrCat(name, " is weak or takes any arguments");
  } else {
    use = Reader(*this, *body).Read();
  }
  return uses_[key] = use;
}

}  // namespace dcfs
