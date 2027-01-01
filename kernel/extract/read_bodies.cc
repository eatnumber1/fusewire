// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/read_bodies.h"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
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

// Whether the two are one type, but for a `const` or a `volatile`.
bool Same(QualType one, QualType other) {
  return one.getCanonicalType().getUnqualifiedType() ==
         other.getCanonicalType().getUnqualifiedType();
}

// container_of: the field that the address is of, in a struct that it makes the
// address of, and the address.
struct Container {
  const clang::FieldDecl *absl_nullable field = nullptr;
  const Expr *absl_nullable address = nullptr;
};

Container ContainerIn(const Expr *absl_nullable e) {
  const auto *block =
      e == nullptr ? nullptr
                   : llvm::dyn_cast<clang::StmtExpr>(e->IgnoreParens());
  if (block == nullptr) {
    return {};
  }
  std::vector<const Stmt *absl_nonnull> parts = PartsOf(block->getSubStmt());
  const auto *cast =
      parts.empty() ? nullptr
                    : llvm::dyn_cast<CastExpr>(
                          llvm::isa<Expr>(parts.back())
                              ? llvm::cast<Expr>(parts.back())->IgnoreParens()
                              : parts.back());
  const auto *less =
      cast == nullptr ? nullptr
                      : llvm::dyn_cast<BinaryOperator>(
                            cast->getSubExpr()->IgnoreParens());
  if (less == nullptr || less->getOpcode() != clang::BO_Sub) {
    return {};
  }
  const auto *offset = llvm::dyn_cast<clang::OffsetOfExpr>(
      less->getRHS()->IgnoreParenImpCasts());
  if (offset == nullptr || offset->getNumComponents() != 1 ||
      offset->getComponent(0).getKind() != clang::OffsetOfNode::Field ||
      !cast->getType()->isPointerType() ||
      !Same(offset->getTypeSourceInfo()->getType(),
            cast->getType()->getPointeeType())) {
    return {};
  }
  Container found{.field = offset->getComponent(0).getField()};
  const VarDecl *from = LocalNamedBy(less->getLHS()->IgnoreParenImpCasts());
  parts.pop_back();
  for (const Stmt *part : parts) {
    const auto *declared = llvm::dyn_cast<clang::DeclStmt>(part);
    if (declared == nullptr) {
      return {};
    }
    for (const clang::Decl *d : declared->decls()) {
      const auto *variable = llvm::dyn_cast<VarDecl>(d);
      if (variable != nullptr && variable == from &&
          variable->getInit() != nullptr) {
        found.address = variable->getInit()->IgnoreParenCasts();
      } else if (!llvm::isa<clang::StaticAssertDecl>(d)) {
        return {};
      }
    }
  }
  if (found.address == nullptr) {
    // Since 7.3 container_of has no local of its own.
    found.address = less->getLHS()->IgnoreParenCasts();
  }
  // IgnoreParenCasts took a load away too, which changes no type.
  if (!found.address->getType()->isPointerType() ||
      !Same(found.address->getType()->getPointeeType(),
            found.field->getType())) {
    return {};
  }
  return found;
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
    while (before != given_.size() + outer_.size()) {
      before = given_.size() + outer_.size();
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
      return given_.contains(variable) || outer_.contains(variable);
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

  // `local` has the address of a struct that `field` may be in. It is none where
  // the address is that of a list's head, so what CheckOuter allows is no more
  // than what may be done with the address of the field itself.
  void MakeOuter(const VarDecl &local, const clang::FieldDecl &field) {
    if (auto [it, is_new] = outer_.try_emplace(&local, &field);
        !is_new && it->second != &field) {
      Refuse("has two containers in one local");
    }
  }

  // The field that `e` is in what a local of MakeOuter is the address of, where
  // `is_read` says that no more is done than to load it.
  bool IsOfOuter(const Expr &e, bool is_read) const {
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(e.IgnoreParens());
    const VarDecl *local =
        member == nullptr || !member->isArrow()
            ? nullptr
            : LocalNamedBy(member->getBase()->IgnoreParenImpCasts());
    auto it = local == nullptr ? outer_.end() : outer_.find(local);
    return it != outer_.end() &&
           (member->getMemberDecl() == it->second ||
            (is_read && member->getType()->isIntegralOrEnumerationType()));
  }

  // Whether `s` uses such a local, and only so; no part of it is to be checked.
  bool CheckOuter(const Stmt &s) {
    if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(&s);
        declared != nullptr && declared->isSingleDecl()) {
      const auto *local = llvm::dyn_cast<VarDecl>(declared->getSingleDecl());
      if (local != nullptr && outer_.contains(local)) {
        Container c = ContainerIn(local->getInit());
        if (const Expr *address = c.address; address != nullptr) {
          Check(address);
          return true;
        }
      }
    }
    if (const auto *assign = llvm::dyn_cast<BinaryOperator>(&s);
        assign != nullptr && assign->getOpcode() == clang::BO_Assign) {
      const VarDecl *local = LocalNamedBy(assign->getLHS());
      Container c = ContainerIn(assign->getRHS());
      if (const Expr *address = c.address;
          local != nullptr && outer_.contains(local) && address != nullptr) {
        Check(address);
        return true;
      }
    }
    if (const auto *cast = llvm::dyn_cast<CastExpr>(&s);
        cast != nullptr && cast->getCastKind() == clang::CK_LValueToRValue &&
        IsOfOuter(*cast->getSubExpr(), true)) {
      return true;
    }
    const auto *e = llvm::dyn_cast<Expr>(&s);
    if (e == nullptr) {
      return false;
    }
    if (const VarDecl *local = LocalNamedBy(e);
        local != nullptr && outer_.contains(local)) {
      Refuse("uses what an address may not be in");
    }
    return IsOfOuter(*e, false);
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
        if (variable == nullptr || variable->getInit() == nullptr ||
            !IsGiven(*variable->getInit())) {
          continue;
        }
        if (Container c = ContainerIn(variable->getInit());
            c.field != nullptr) {
          MakeOuter(*variable, *c.field);
        } else {
          given_.insert(variable);
        }
      }
    }
    if (const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
        assign != nullptr && assign->isAssignmentOp() &&
        IsGiven(*assign->getRHS())) {
      const VarDecl *local = LocalNamedBy(assign->getLHS());
      if (Container c = ContainerIn(assign->getRHS());
          c.field != nullptr && local != nullptr) {
        MakeOuter(*local, *c.field);
      } else {
        GiveLocals(assign->getLHS());
      }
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
    if (CheckOuter(*s)) {
      return;
    }
    if (const auto *branch = llvm::dyn_cast<clang::IfStmt>(s);
        branch != nullptr && IsNever(*branch)) {
      return;
    }
    if (const auto *e = llvm::dyn_cast<Expr>(s)) {
      CheckExpr(*e);
    } else if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s)) {
      CheckDeclared(*declared);
    } else if (const auto *ret = llvm::dyn_cast<clang::ReturnStmt>(s)) {
      if (ret->getRetValue() != nullptr && IsGiven(*ret->getRetValue())) {
        use_.returns = true;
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

  // Whether `branch` has nothing that is run, as what a config leaves out.
  bool IsNever(const clang::IfStmt &branch) const {
    clang::Expr::EvalResult result;
    return branch.getElse() == nullptr && branch.getInit() == nullptr &&
           branch.getCond()->EvaluateAsInt(result, f_.getASTContext()) &&
           result.Val.getInt() == 0 && !HasLabel(branch.getThen());
  }

  static bool HasLabel(const Stmt *absl_nonnull s) {
    for (const Stmt *part : PartsOf(s)) {
      if (HasLabel(part)) {
        return true;
      }
    }
    return llvm::isa<clang::LabelStmt, clang::SwitchCase>(s);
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
        // One of a `void *` loads nothing, and is refused when it becomes
        // something else.
        if (Same(sub.getType(), cast.getType()) ||
            (sub.getType()->isPointerType() &&
             cast.getType()->isPointerType() &&
             (Same(sub.getType()->getPointeeType(),
                   cast.getType()->getPointeeType()) ||
              cast.getType()->isVoidPointerType()))) {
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
  absl::flat_hash_map<const VarDecl *, const clang::FieldDecl *> outer_ = {};
  BodyUse use_ = {};
};

}  // namespace

ReadBodies::ReadBodies(Row row, std::span<clang::ASTContext *const> more)
    : row_(std::move(row)) {
  for (const clang::ASTContext *unit : more) {
    for (const clang::Decl *d : unit->getTranslationUnitDecl()->decls()) {
      const auto *f = llvm::dyn_cast<FunctionDecl>(d);
      if (f != nullptr && f->doesThisDeclarationHaveABody() &&
          f->isExternallyVisible()) {
        more_[f->getName().str()] = f;
      }
    }
  }
}

const FunctionDecl *absl_nullable ReadBodies::BodyOf(
    const FunctionDecl &f) const {
  if (const FunctionDecl *body = f.getDefinition();
      body != nullptr || !f.isExternallyVisible()) {
    return body;
  }
  auto it = more_.find(f.getName().str());
  return it == more_.end() ? nullptr : it->second;
}

BodyUse ReadBodies::Of(const FunctionDecl &f) {
  const FunctionDecl *body = BodyOf(f);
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
