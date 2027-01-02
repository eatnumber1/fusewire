// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/copy_ways.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/flat_hash_set.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/program.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::Expr;
using clang::FunctionDecl;
using clang::Stmt;
using clang::VarDecl;
using Function = FuseFunction;

// Beside the two ways: the state is all zero, which is in where nothing else is
// said.
constexpr unsigned kCleared = 4;

// Adds to `values` what `assign` stores in `var`, or in a part of it.
void AddStore(const clang::BinaryOperator &assign,
              const VarDecl *absl_nonnull var, Values &values) {
  const Expr *left = assign.getLHS()->IgnoreParens();
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(left);
  if (ref != nullptr && ref->getDecl() == var) {
    values.of.push_back(assign.getRHS());
    return;
  }
  const auto *member = llvm::dyn_cast<clang::MemberExpr>(left);
  while (member != nullptr && !member->isArrow()) {
    left = member->getBase()->IgnoreParens();
    member = llvm::dyn_cast<clang::MemberExpr>(left);
  }
  ref = llvm::dyn_cast<clang::DeclRefExpr>(left);
  if (ref != nullptr && ref->getDecl() == var) {
    values.whole = false;
  }
}

// Whether `s` may change `var`, a scalar, by no assignment: assembly's output,
// a count, or one that has its address and is not of `known`.
bool ChangesOtherwise(const Stmt *absl_nonnull s,
                      const VarDecl *absl_nonnull var,
                      const absl::flat_hash_set<const Expr *> &known) {
  if (const auto *assembly = llvm::dyn_cast<clang::GCCAsmStmt>(s)) {
    return absl::c_any_of(assembly->outputs(), [&](const Expr *absl_nonnull e) {
      return VariableOf(e) == var;
    });
  }
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s);
  if (unary == nullptr || VariableOf(unary->getSubExpr()) != var ||
      !var->getType()->isScalarType()) {
    return false;
  }
  // A pointer that is counted is in what it was in.
  return unary->getOpcode() == clang::UO_AddrOf
             ? !known.contains(unary)
             : unary->isIncrementDecrementOp() &&
                   !var->getType()->isPointerType();
}

std::optional<int64_t> Int(const Expr *absl_nonnull e, const Function &in) {
  Expr::EvalResult result;
  return e->EvaluateAsInt(result, in.decl->getASTContext())
             ? result.Val.getInt().tryExtValue()
             : std::nullopt;
}

// Whether `call`, of `f`, is memset(STATE, 0, sizeof(struct fuse_copy_state)).
bool Clears(const clang::CallExpr &call, const Function &f) {
  const FunctionDecl *callee = call.getDirectCallee();
  if (callee == nullptr || NameOf(callee) != "memset") {
    return false;
  }
  const ASTContext &context = f.decl->getASTContext();
  int64_t size = context
                     .getTypeSizeInChars(call.getArg(0)
                                             ->IgnoreParenImpCasts()
                                             ->getType()
                                             ->getPointeeType())
                     .getQuantity();
  return Int(call.getArg(1), f) == 0 && Int(call.getArg(2), f) == size;
}

// Whether `e` is the `write` of the state that `state` is or leads to.
bool IsWay(const Expr *absl_nonnull e, const VarDecl *absl_nonnull state) {
  const auto *member = llvm::dyn_cast<clang::MemberExpr>(e->IgnoreParens());
  return member != nullptr && VariableOf(member->getBase()) == state &&
         FieldOf(member)->getName() == "write";
}

// Whether `f` uses the way of `state` but to read it, or to store one there: by
// its address somebody else may.
bool GivesWayAway(const Function &f, const VarDecl *absl_nonnull state) {
  absl::flat_hash_set<const Expr *> known;
  for (const Stmt *s : f.stmts) {
    if (const auto *cast = llvm::dyn_cast<clang::CastExpr>(s);
        cast != nullptr && cast->getCastKind() == clang::CK_LValueToRValue) {
      known.insert(cast->getSubExpr()->IgnoreParens());
    } else if (const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
               assign != nullptr && assign->isAssignmentOp()) {
      known.insert(assign->getLHS()->IgnoreParens());
    }
  }
  return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
    return member != nullptr && IsWay(member, state) && !known.contains(member);
  });
}

// Whether each run of `f` stores a way in `state`, and clears none after it.
bool SetsAlways(const Function &f, const VarDecl *absl_nonnull state) {
  auto own = f.decl->getBody()->children();
  bool sets = false;
  for (const Stmt *s : f.stmts) {
    // It may be left, or a part of it be passed by, before the store.
    if (llvm::isa<clang::ReturnStmt, clang::LabelStmt>(s)) {
      return false;
    }
    const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
    const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
    if (call != nullptr && Clears(*call, f)) {
      sets = false;
    } else if (assign != nullptr && IsWay(assign->getLHS(), state) &&
               absl::c_linear_search(own, s)) {
      sets = true;
    }
  }
  return sets;
}

// Whether `s` names `state`, or may go past what is after it.
bool NamesOrJumps(const Stmt *absl_nonnull s,
                  const VarDecl *absl_nonnull state) {
  Statements parts;
  parts.TraverseStmt(s);
  return absl::c_any_of(parts.all, [&](const Stmt *absl_nonnull one) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(one);
    return llvm::isa<clang::GotoStmt>(one) ||
           (ref != nullptr && ref->getDecl() == state);
  });
}

// Where `f` names the variable `state` but to use a field of what it is or
// leads to, to give it to a call, or to ask its size.
bool IsUsedOtherwise(const Function &f, const VarDecl *absl_nonnull state) {
  absl::flat_hash_set<const Stmt *> known;
  for (const Stmt *s : f.stmts) {
    if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(s)) {
      known.insert(Bare(member->getBase()));
    } else if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s)) {
      for (const Expr *argument : call->arguments()) {
        known.insert(Bare(argument));
      }
    } else if (const auto *size =
                   llvm::dyn_cast<clang::UnaryExprOrTypeTraitExpr>(s);
               size != nullptr && !size->isArgumentType()) {
      known.insert(Bare(size->getArgumentExpr()));
    }
  }
  return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    return ref != nullptr && ref->getDecl() == state && !known.contains(ref);
  });
}

}  // namespace

const Expr *absl_nonnull Bare(const Expr *absl_nonnull e) {
  for (;;) {
    e = e->IgnoreParenCasts();
    const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(e);
    if (unary == nullptr || (unary->getOpcode() != clang::UO_AddrOf &&
                             unary->getOpcode() != clang::UO_Deref)) {
      return e;
    }
    e = unary->getSubExpr();
  }
}

const VarDecl *absl_nullable VariableOf(const Expr *absl_nonnull e) {
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(Bare(e));
  return ref == nullptr ? nullptr : llvm::dyn_cast<VarDecl>(ref->getDecl());
}

Values GivenIn(const FuseFunction &f, const VarDecl *absl_nonnull var,
               const absl::flat_hash_set<const Expr *> &known) {
  Values values = {.whole = var->hasLocalStorage()};
  if (var->hasInit()) {
    values.of.push_back(var->getInit());
  }
  for (const Stmt *s : f.stmts) {
    const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
    if (assign != nullptr && assign->isAssignmentOp()) {
      AddStore(*assign, var, values);
    }
    if (ChangesOtherwise(s, var, known)) {
      values.whole = false;
    }
  }
  return values;
}

// A call and the calls that lead to it, for the values of its parameters.
struct CopyWays::Frame {
  const clang::CallExpr *absl_nonnull call;
  const Function *absl_nonnull caller;
  const Frame *absl_nullable outer = nullptr;
};

// An expression, and the call its function was run by.
struct CopyWays::Place {
  const Expr *absl_nonnull e;
  const Function *absl_nonnull in;
  const Frame *absl_nullable frame = nullptr;
};

// The variable that is, or leads to, the state a function is given.
struct CopyWays::Setting {
  const Function *absl_nonnull in;
  const VarDecl *absl_nonnull state;
  const Frame *absl_nullable frame = nullptr;
};

CopyWays::CopyWays(const FuseProgram &program) : program_(program) {
  for (const auto &f : program_.functions()) {
    CollectCalls(*f);
    CollectTaken(f->stmts);
  }
  for (const VarDecl *var : program_.variables()) {
    Statements statements;
    statements.TraverseDecl(var);
    CollectTaken(statements.all);
  }
  SettleWays();
}

void CopyWays::CollectCalls(const Function &f) {
  for (const Stmt *s : f.stmts) {
    if (const Function *callee = program_.Ours(CalleeOf(s))) {
      calls_[callee].emplace_back(llvm::cast<clang::CallExpr>(s), &f);
    }
  }
}

// The functions whose address `stmts` take: named, and not by a call.
void CopyWays::CollectTaken(const std::vector<const Stmt *> &stmts) {
  absl::flat_hash_set<const Expr *> called;
  for (const Stmt *s : stmts) {
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s)) {
      called.insert(call->getCallee()->IgnoreParenImpCasts());
    }
  }
  for (const Stmt *s : stmts) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    if (ref != nullptr && llvm::isa<FunctionDecl>(ref->getDecl()) &&
        !called.contains(ref)) {
      taken_.insert(ref->getDecl()->getNameAsString());
    }
  }
}

// What the callers gave for `at`, where it is a parameter that is only read.
CopyWays::Place CopyWays::GivenBy(Place at) {
  for (;;) {
    const auto *ref =
        llvm::dyn_cast<clang::DeclRefExpr>(at.e->IgnoreParenImpCasts());
    const auto *param =
        ref == nullptr ? nullptr
                       : llvm::dyn_cast<clang::ParmVarDecl>(ref->getDecl());
    const Frame *frame = at.frame;
    if (param == nullptr || frame == nullptr) {
      return at;
    }
    Values values = GivenIn(*at.in, param, {});
    if (!values.of.empty() || !values.whole) {
      return at;
    }
    at = {.e = frame->call->getArg(param->getFunctionScopeIndex()),
          .in = frame->caller,
          .frame = frame->outer};
  }
}

// Whether `at` is not zero, where the calls it is run by say so: by a constant,
// or two that are compared.
std::optional<bool> CopyWays::IsSet(Place at) {
  at = GivenBy(at);
  if (std::optional<int64_t> n = Int(at.e, *at.in)) {
    return *n != 0;
  }
  const auto *compare =
      llvm::dyn_cast<clang::BinaryOperator>(at.e->IgnoreParenImpCasts());
  if (compare == nullptr || !compare->isEqualityOp()) {
    return std::nullopt;
  }
  auto side = [&](const Expr *absl_nonnull e) {
    Place given = GivenBy({.e = e, .in = at.in, .frame = at.frame});
    return Int(given.e, *given.in);
  };
  std::optional<int64_t> left = side(compare->getLHS());
  std::optional<int64_t> right = side(compare->getRHS());
  if (!left.has_value() || !right.has_value()) {
    return std::nullopt;
  }
  return (*left == *right) == (compare->getOpcode() == clang::BO_EQ);
}

// The ways `assign` makes the state go: by its `write`, or as another one. None
// when it stores in no state of that name.
unsigned CopyWays::WayStored(const clang::BinaryOperator &assign,
                             const Setting &setting) {
  if (VariableOf(assign.getLHS()) == setting.state) {
    return kIn | kOut;
  }
  if (!IsWay(assign.getLHS(), setting.state)) {
    return 0;
  }
  std::optional<bool> set = assign.getOpcode() == clang::BO_Assign
                                ? IsSet({.e = assign.getRHS(),
                                         .in = setting.in,
                                         .frame = setting.frame})
                                : std::nullopt;
  if (!set.has_value()) {
    return kIn | kOut;
  }
  return *set ? kOut : kIn;
}

// The ways that `call`, of the setting's function, makes the state go that it
// is given: what is in fs/fuse is added to `work`, and what anything else but
// Clears does with it is not known.
unsigned CopyWays::WaysGiven(const clang::CallExpr &call,
                             const Setting &setting, std::deque<Frame> &frames,
                             std::vector<Setting> &work) const {
  unsigned ways = 0;
  const Function *callee = program_.Ours(call.getDirectCallee());
  for (unsigned i = 0; i < call.getNumArgs(); ++i) {
    if (VariableOf(call.getArg(i)) != setting.state) {
      continue;
    }
    if (callee == nullptr || i >= callee->decl->getNumParams()) {
      ways |= Clears(call, *setting.in) ? kCleared : kIn | kOut;
      continue;
    }
    const Frame *outer = setting.frame;
    frames.push_back({.call = &call, .caller = setting.in, .outer = outer});
    work.push_back({.in = callee,
                    .state = callee->decl->getParamDecl(i),
                    .frame = &frames.back()});
  }
  return ways;
}

// The ways that one function makes a state go by its own stores, and WaysGiven.
// Where it clears the state and may store no way after that, in is one.
unsigned CopyWays::WaysHere(const Setting &setting, std::deque<Frame> &frames,
                            std::vector<Setting> &work) const {
  const Function &in = *setting.in;
  const VarDecl *state = setting.state;
  unsigned ways =
      IsUsedOtherwise(in, state) || GivesWayAway(in, state) ? kIn | kOut : 0;
  for (const Stmt *s : in.stmts) {
    const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
    if (assign != nullptr && assign->isAssignmentOp()) {
      ways |= WayStored(*assign, setting);
    }
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s)) {
      ways |= WaysGiven(*call, setting, frames, work);
    }
  }
  if ((ways & kCleared) != 0 && !SetsAlways(in, state)) {
    ways |= kIn;
  }
  return ways & (kIn | kOut);
}

// The ways that `f`, and those it gives it to, make the state go that the
// variable `state` is or leads to.
unsigned CopyWays::WaysSet(const Function &f,
                           const VarDecl *absl_nonnull state) const {
  // The calls of no kernel come near; those of a recursion have no end.
  constexpr size_t kMostCalls = 10000;
  std::deque<Frame> frames;  // a frame's address holds as more are added
  std::vector<Setting> work = {{.in = &f, .state = state}};
  unsigned ways = 0;
  while (!work.empty()) {
    if (frames.size() > kMostCalls) {
      return kIn | kOut;
    }
    Setting setting = work.back();
    work.pop_back();
    ways |= WaysHere(setting, frames, work);
  }
  return ways;
}

// Whether the first that `f` does with its variable `state`, one that it gives
// to a call, is to have a function set the way of it.
bool CopyWays::IsSetFirst(const Function &f,
                          const VarDecl *absl_nonnull state) const {
  auto all = f.decl->getBody()->children();
  const Stmt *first = *absl::c_find_if(
      all, [&](const Stmt *absl_nonnull s) { return NamesOrJumps(s, state); });
  const Function *callee = program_.Ours(CalleeOf(first));
  if (callee == nullptr) {
    return false;
  }
  const auto *call = llvm::cast<clang::CallExpr>(first);
  return call->getNumArgs() == callee->decl->getNumParams() &&
         VariableOf(call->getArg(0)) == state &&
         SetsAlways(*callee, callee->decl->getParamDecl(0));
}

unsigned CopyWays::Of(const Expr *absl_nonnull state, const Function &f) const {
  const VarDecl *var = VariableOf(state);
  if (var == nullptr || !IsRecord(var->getType(), kCopyState)) {
    return kIn | kOut;
  }
  if (llvm::isa<clang::ParmVarDecl>(var)) {
    auto it = ways_.find(var);
    return it == ways_.end() ? 0 : it->second;
  }
  unsigned ways = WaysSet(f, var);
  if (ways == 0 || var->hasInit() || !var->hasLocalStorage() ||
      var->getType()->isPointerType()) {
    return kIn | kOut;
  }
  return IsSetFirst(f, var) ? ways : ways | kIn;
}

// Adds to the ways of `p`, a state that `f` is given, those that each caller
// gives; whether there was one that was not known.
bool CopyWays::SettleWay(const Function &f,
                         const clang::ParmVarDecl *absl_nonnull p) {
  unsigned ways = CalledPlainly(f) ? 0 : kIn | kOut;
  for (const auto &[call, caller] : calls_[&f]) {
    ways |= Of(call->getArg(p->getFunctionScopeIndex()), *caller);
  }
  unsigned &known = ways_[p];
  bool more = (known | ways) != known;
  known |= ways;
  return more;
}

void CopyWays::SettleWays() {
  bool changed = true;
  while (changed) {
    changed = false;
    for (const auto &f : program_.functions()) {
      for (const clang::ParmVarDecl *param : f->decl->parameters()) {
        if (IsRecord(param->getType(), kCopyState) && SettleWay(*f, param)) {
          changed = true;
        }
      }
    }
  }
}

}  // namespace dcfs
