// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/read_bodies.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclBase.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/Builtins.h"
#include "kernel/extract/kernel_functions.h"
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

// Puts the parts of `s` on `work`, the first of them last.
void AddParts(const Stmt *absl_nonnull s,
              std::vector<const Stmt *absl_nonnull> &work) {
  std::vector<const Stmt *absl_nonnull> parts = PartsOf(s);
  work.insert(work.end(), parts.rbegin(), parts.rend());
}

// `s` and all that is in it, each before its parts.
std::vector<const Stmt *absl_nonnull> AllIn(const Stmt *absl_nonnull s) {
  std::vector<const Stmt *absl_nonnull> all;
  std::vector<const Stmt *absl_nonnull> work = {s};
  while (!work.empty()) {
    const Stmt *each = work.back();
    work.pop_back();
    all.push_back(each);
    AddParts(each, work);
  }
  return all;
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

// The `(TYPE *)(ADDRESS - offsetof(TYPE, FIELD))` that `last` is.
struct Subtraction {
  const clang::FieldDecl *absl_nonnull field;
  const Expr *absl_nonnull address;
};

std::optional<Subtraction> SubtractionIn(const Stmt *absl_nonnull last) {
  const auto *e = llvm::dyn_cast<Expr>(last);
  const auto *cast =
      e == nullptr ? nullptr : llvm::dyn_cast<CastExpr>(e->IgnoreParens());
  const auto *less = cast == nullptr
                         ? nullptr
                         : llvm::dyn_cast<BinaryOperator>(
                               cast->getSubExpr()->IgnoreParens());
  if (less == nullptr || less->getOpcode() != clang::BO_Sub) {
    return std::nullopt;
  }
  // In C the first component is a field, and a block that has the value of a
  // pointer ends in one.
  const auto *offset = llvm::dyn_cast<clang::OffsetOfExpr>(
      less->getRHS()->IgnoreParenImpCasts());
  if (offset == nullptr || offset->getNumComponents() != 1 ||
      !Same(offset->getTypeSourceInfo()->getType(),
            cast->getType()->getPointeeType())) {
    return std::nullopt;
  }
  return Subtraction{.field = offset->getComponent(0).getField(),
                     .address = less->getLHS()};
}

// What `part` declares `from`, if it is not null, to be; nothing where it does
// something else too.
std::optional<const Expr *absl_nullable> DeclaredAs(
    const Stmt *absl_nonnull part, const VarDecl *absl_nullable from) {
  const auto *declared = llvm::dyn_cast<clang::DeclStmt>(part);
  if (declared == nullptr) {
    return std::nullopt;
  }
  const Expr *init = nullptr;
  for (const clang::Decl *d : declared->decls()) {
    const auto *variable = llvm::dyn_cast<VarDecl>(d);
    if (variable != nullptr && variable == from) {
      init = variable->getInit();
    } else if (!llvm::isa<clang::StaticAssertDecl>(d)) {
      return std::nullopt;
    }
  }
  return init;
}

}  // namespace

Container ContainerIn(const Expr *absl_nullable e) {
  const auto *block =
      e == nullptr ? nullptr
                   : llvm::dyn_cast<clang::StmtExpr>(e->IgnoreParens());
  if (block == nullptr) {
    return {};
  }
  std::vector<const Stmt *absl_nonnull> parts = PartsOf(block->getSubStmt());
  // It has the value of its last part.
  std::optional<Subtraction> less = SubtractionIn(parts.back());
  if (!less.has_value()) {
    return {};
  }
  // Since 7.3 container_of has no local of its own.
  const Expr *address = less->address;
  const VarDecl *from = LocalNamedBy(address->IgnoreParenImpCasts());
  parts.pop_back();
  for (const Stmt *part : parts) {
    std::optional<const Expr *absl_nullable> init = DeclaredAs(part, from);
    if (!init.has_value()) {
      return {};
    }
    if (const Expr *is = *init; is != nullptr) {
      address = is;
    }
  }
  // This takes a load away too, which changes no type.
  address = address->IgnoreParenCasts();
  if (!address->getType()->isPointerType() ||
      !Same(address->getType()->getPointeeType(), less->field->getType())) {
    return {};
  }
  return {.field = less->field, .address = address};
}

namespace {

constexpr std::string_view kCallsWhatItIsGiven =
    "gives an address to a function that has no name";

// One body.
class Reader {
 public:
  // `f` has a body.
  Reader(const ReadBodies &bodies, const FunctionDecl &f)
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
    const Stmt *body = f_.getBody();
    std::vector<const Stmt *absl_nonnull> all = AllIn(body);
    size_t before = 0;
    while (before != given_.size() + outer_.size()) {
      before = given_.size() + outer_.size();
      for (const Stmt *s : all) {
        FindGiven(*s);
      }
    }
    Check(body);
    if (use_.calls_back.has_value()) {
      bool is_all = use_.why_not.empty() && use_.does == Handling::kReads;
      Refuse(kCallsWhatItIsGiven);
      if (!is_all) {
        use_.calls_back.reset();
      }
    }
    use_.is_known = use_.why_not.empty();
    return use_;
  }

  // The first function that it calls of which nothing is found yet, so that
  // what Read returned says nothing.
  const FunctionDecl *absl_nullable waits_for() const { return waits_for_; }

 private:
  void Refuse(std::string_view why) {
    if (use_.why_not.empty()) {
      use_.why_not = absl::StrCat(std::string_view(f_.getName()), " ", why);
    }
  }

  // Whether `s` names a local that has an address that was given, or one that
  // was loaded through it.
  bool Names(const Stmt *absl_nonnull s) const {
    return absl::c_any_of(AllIn(s), [&](const Stmt *absl_nonnull part) {
      const VarDecl *variable = LocalNamedBy(part);
      return variable != nullptr &&
             (given_.contains(variable) || outer_.contains(variable));
    });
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

  // The address that `s` makes such a local the container of; null for none.
  const Expr *absl_nullable MadeOuterFrom(const Stmt &s) const {
    const VarDecl *local = nullptr;
    const Expr *made = nullptr;
    if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(&s);
        declared != nullptr && declared->isSingleDecl()) {
      local = llvm::dyn_cast<VarDecl>(declared->getSingleDecl());
      made = local == nullptr ? nullptr : local->getInit();
    } else if (const auto *assign = llvm::dyn_cast<BinaryOperator>(&s);
               assign != nullptr && assign->getOpcode() == clang::BO_Assign) {
      local = LocalNamedBy(assign->getLHS());
      made = assign->getRHS();
    }
    return local != nullptr && outer_.contains(local)
               ? ContainerIn(made).address
               : nullptr;
  }

  // Whether `s` uses such a local, and only so; no part of it is to be checked.
  bool CheckOuter(const Stmt &s) {
    if (const Expr *address = MadeOuterFrom(s); address != nullptr) {
      to_check_.push_back(address);
      return true;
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
    for (const Stmt *part : AllIn(s)) {
      if (const VarDecl *variable = LocalNamedBy(part);
          variable != nullptr && (IsPointer(variable->getType()) ||
                                  variable->getType()->isRecordType())) {
        given_.insert(variable);
      }
    }
  }

  // `value` is stored in `local`, or for null in what `in` names.
  void Give(const Expr &value, const VarDecl *absl_nullable local,
            const Stmt *absl_nullable in) {
    if (!IsGiven(value)) {
      return;
    }
    Container c = ContainerIn(&value);
    if (const clang::FieldDecl *field = c.field;
        field != nullptr && local != nullptr) {
      MakeOuter(*local, *field);
    } else if (const Stmt *named = in; named != nullptr) {
      GiveLocals(named);
    } else {
      given_.insert(local);
    }
  }

  // The locals that `s`, without its parts, may put such an address in.
  void FindGiven(const Stmt &s) {
    if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(&s)) {
      for (const clang::Decl *d : declared->decls()) {
        const auto *variable = llvm::dyn_cast<VarDecl>(d);
        if (variable != nullptr && variable->getInit() != nullptr) {
          Give(*variable->getInit(), variable, nullptr);
        }
      }
    } else if (const auto *assign = llvm::dyn_cast<BinaryOperator>(&s);
               assign != nullptr && assign->isAssignmentOp()) {
      Give(*assign->getRHS(), LocalNamedBy(assign->getLHS()),
           assign->getLHS());
    } else if (const auto *u = llvm::dyn_cast<UnaryOperator>(&s);
               u != nullptr && u->getOpcode() == clang::UO_AddrOf &&
               (IsPointer(u->getSubExpr()->getType()) ||
                u->getSubExpr()->getType()->isRecordType())) {
      // Who has the address of a local may put anything in it.
      GiveLocals(u->getSubExpr());
    }
  }

  void Check(const Stmt *absl_nonnull s) {
    to_check_ = {s};
    while (!to_check_.empty()) {
      const Stmt *each = to_check_.back();
      to_check_.pop_back();
      if (CheckOne(each)) {
        AddParts(each, to_check_);
      }
    }
  }

  // Whether the parts of `s` are to be checked too.
  bool CheckOne(const Stmt *absl_nonnull s) {
    if (llvm::isa<clang::UnaryExprOrTypeTraitExpr>(s)) {
      return false;  // sizeof runs nothing
    }
    if (CheckOuter(*s)) {
      return false;
    }
    if (const auto *branch = llvm::dyn_cast<clang::IfStmt>(s);
        branch != nullptr && IsNever(*branch)) {
      return false;
    }
    if (const auto *e = llvm::dyn_cast<Expr>(s)) {
      CheckExpr(*e);
    } else if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s)) {
      CheckDeclared(*declared);
    } else if (const auto *ret = llvm::dyn_cast<clang::ReturnStmt>(s)) {
      use_.returns |=
          ret->getRetValue() != nullptr && IsGiven(*ret->getRetValue());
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
    return true;
  }

  // Whether `branch` has nothing that is run, as what a config leaves out.
  bool IsNever(const clang::IfStmt &branch) const {
    clang::Expr::EvalResult result;
    return branch.getElse() == nullptr &&
           branch.getCond()->EvaluateAsInt(result, f_.getASTContext()) &&
           result.Val.getInt() == 0 && !HasLabel(branch.getThen());
  }

  static bool HasLabel(const Stmt *absl_nonnull s) {
    return absl::c_any_of(AllIn(s), [](const Stmt *absl_nonnull part) {
      return llvm::isa<clang::LabelStmt, clang::SwitchCase>(part);
    });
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
        // something else. In C, only pointers change their type so.
        if (Same(sub.getType(), cast.getType()) ||
            Same(sub.getType()->getPointeeType(),
                 cast.getType()->getPointeeType()) ||
            cast.getType()->isVoidPointerType()) {
          return;
        }
        break;
      default:
        break;
    }
    Refuse(absl::StrCat("makes ", cast.getType().getAsString(), " of a ",
                        sub.getType().getAsString()));
  }

  // The parameter that `e` loads, where no more is ever done with it.
  const clang::ParmVarDecl *absl_nullable LoadedParameter(
      const Expr *absl_nonnull e) const {
    const auto *param = llvm::dyn_cast_or_null<clang::ParmVarDecl>(
        LocalNamedBy(e->IgnoreParenCasts()));
    if (param == nullptr) {
      return nullptr;
    }
    int others = 0;  // the uses that do not load it
    for (const Stmt *s : AllIn(f_.getBody())) {
      const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
      const auto *cast = llvm::dyn_cast<CastExpr>(s);
      others += ref != nullptr && ref->getDecl() == param ? 1 : 0;
      others -= cast != nullptr &&
                        cast->getCastKind() == clang::CK_LValueToRValue &&
                        LocalNamedBy(cast->getSubExpr()) == param
                    ? 1
                    : 0;
    }
    return others == 0 ? param : nullptr;
  }

  std::optional<CallsBack> CallsBackIn(const CallExpr &call) const {
    const clang::ParmVarDecl *function = LoadedParameter(call.getCallee());
    const clang::ParmVarDecl *address =
        call.getNumArgs() == 1 ? LoadedParameter(call.getArg(0)) : nullptr;
    if (function == nullptr || address == nullptr) {
      return std::nullopt;
    }
    return CallsBack{.function = function->getFunctionScopeIndex(),
                     .address = address->getFunctionScopeIndex()};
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
      std::optional<CallsBack> back = CallsBackIn(call);
      if (!back.has_value() || use_.calls_back.has_value()) {
        Refuse(kCallsWhatItIsGiven);
      }
      use_.calls_back = back;
      return;
    }
    if (callee->getBuiltinID() == clang::Builtin::BI__builtin_constant_p) {
      return;  // runs nothing
    }
    const BodyUse *use = bodies_.Found(*callee);
    if (use == nullptr) {
      waits_for_ = waits_for_ == nullptr ? callee : waits_for_;
    } else if (!use->is_known) {
      Refuse(absl::StrCat("> ", use->why_not));
    } else if (use->does == Handling::kKeeps) {
      use_.does = Handling::kKeeps;
    }
  }

  const ReadBodies &bodies_;
  const FunctionDecl &f_;
  absl::flat_hash_set<const VarDecl *> given_ = {};
  absl::flat_hash_map<const VarDecl *, const clang::FieldDecl *> outer_ = {};
  BodyUse use_ = {};
  const FunctionDecl *absl_nullable waits_for_ = nullptr;
  std::vector<const Stmt *absl_nonnull> to_check_ = {};
};

// The constant that `e` always is; nothing for none.
std::optional<int64_t> AlwaysIs(const Expr *absl_nonnull e,
                                const clang::ASTContext &context) {
  Expr::EvalResult result;
  if (!e->getType()->isIntegralOrEnumerationType() ||
      !e->EvaluateAsInt(result, context)) {
    return std::nullopt;
  }
  return result.Val.getInt().tryExtValue();
}

// The local number that `e` is the value of, with no conversion.
const VarDecl *absl_nullable LoadedBy(const Expr *absl_nonnull e) {
  const auto *load = llvm::dyn_cast<CastExpr>(e->IgnoreParens());
  if (load == nullptr || load->getCastKind() != clang::CK_LValueToRValue) {
    return nullptr;
  }
  return LocalNamedBy(load->getSubExpr());
}

// Adds to `values` all that `local` of `body` is ever set to. False where that
// is not known: it must start as a constant, and only be loaded and set to
// constants by its name.
bool AddValuesOf(const VarDecl &local, const FunctionDecl &body,
                 std::vector<int64_t> &values) {
  const clang::ASTContext &context = body.getASTContext();
  std::vector<const Expr *absl_nonnull> set_to;
  if (local.getInit() == nullptr) {
    return false;
  }
  set_to.push_back(local.getInit());
  int others = 0;  // the uses that are neither
  for (const Stmt *s : AllIn(body.getBody())) {
    if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
        ref != nullptr && ref->getDecl() == &local) {
      ++others;
    } else if (const auto *cast = llvm::dyn_cast<CastExpr>(s);
               cast != nullptr &&
               cast->getCastKind() == clang::CK_LValueToRValue &&
               LocalNamedBy(cast->getSubExpr()) == &local) {
      --others;
    } else if (const auto *b = llvm::dyn_cast<BinaryOperator>(s);
               b != nullptr && b->getOpcode() == clang::BO_Assign &&
               LocalNamedBy(b->getLHS()) == &local) {
      --others;
      set_to.push_back(b->getRHS());
    }
  }
  for (const Expr *e : set_to) {
    std::optional<int64_t> value = AlwaysIs(e, context);
    if (!value.has_value()) {
      return false;
    }
    values.push_back(*value);
  }
  return others == 0;
}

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

const FunctionDecl *absl_nonnull ReadBodies::KeyOf(
    const FunctionDecl &f) const {
  const FunctionDecl *body = BodyOf(f);
  return body == nullptr ? f.getCanonicalDecl() : body;
}

const BodyUse *absl_nullable ReadBodies::Found(const FunctionDecl &f) const {
  auto it = uses_.find(KeyOf(f));
  return it == uses_.end() ? nullptr : &it->second;
}

std::vector<int64_t> ReadBodies::ReturnsOf(const FunctionDecl &f) const {
  const FunctionDecl *body = BodyOf(f);
  if (body == nullptr || body->hasAttr<clang::WeakAttr>()) {
    return {};
  }
  std::vector<int64_t> values;
  for (const Stmt *s : AllIn(body->getBody())) {
    const auto *ret = llvm::dyn_cast<clang::ReturnStmt>(s);
    if (ret == nullptr) {
      continue;
    }
    const Expr *e = ret->getRetValue();
    if (e == nullptr) {
      return {};
    }
    if (std::optional<int64_t> value = AlwaysIs(e, body->getASTContext())) {
      values.push_back(*value);
      continue;
    }
    const VarDecl *local = LoadedBy(e);
    if (local == nullptr || !AddValuesOf(*local, *body, values)) {
      return {};
    }
  }
  return values;
}

std::variant<BodyUse, const FunctionDecl *absl_nonnull> ReadBodies::Look(
    const FunctionDecl &f) {
  const FunctionDecl *body = BodyOf(f);
  std::string name(std::string_view(f.getName()));
  if (const KernelFunction *row = row_(f)) {
    bool is_known =
        row->does == Handling::kReads || row->does == Handling::kKeeps;
    return BodyUse{
        .is_known = is_known,
        .does = row->does,
        .why_not = is_known ? "" : absl::StrCat(name, " ", row->clause)};
  }
  if (body == nullptr) {
    return BodyUse{.why_not = absl::StrCat(name, " has no body here")};
  }
  if (body->hasAttr<clang::WeakAttr>() || body->isVariadic()) {
    return BodyUse{.why_not =
                       absl::StrCat(name, " is weak or takes any arguments")};
  }
  Reader reader(*this, *body);
  BodyUse use = reader.Read();
  if (const FunctionDecl *waits_for = reader.waits_for()) {
    return waits_for;
  }
  return use;
}

BodyUse ReadBodies::Of(const FunctionDecl &f) {
  std::vector<const FunctionDecl *absl_nonnull> work;
  if (Found(f) == nullptr) {
    work.push_back(&f);
  }
  while (!work.empty()) {
    const FunctionDecl *each = work.back();
    const FunctionDecl *key = KeyOf(*each);
    // One that comes back to itself finds this, and is refused.
    uses_.try_emplace(
        key, BodyUse{.why_not = absl::StrCat(std::string_view(each->getName()),
                                             " calls itself")});
    auto found = Look(*each);
    if (auto *use = std::get_if<BodyUse>(&found)) {
      uses_[key] = std::move(*use);
      work.pop_back();
    } else {
      work.push_back(std::get<const FunctionDecl *>(found));
    }
  }
  return uses_.at(KeyOf(f));
}

}  // namespace dcfs
