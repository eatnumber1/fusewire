// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/refusals.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::CFGBlock;
using clang::Expr;
using clang::Stmt;
using clang::VarDecl;

// One of the things that a value may be: a number, or what `text` says, of
// which a path may know that it is no error, or the type that it never is below
// 0.
struct Source {
  std::optional<int64_t> number = {};
  std::string text = {};
  bool no_error = false;
  bool never_below_0 = false;

  auto operator<=>(const Source &other) const = default;
};
using Sources = absl::btree_set<Source>;

// A block, and the one that a path goes on to.
using Edge = std::pair<const CFGBlock *, const CFGBlock *>;

// What is known where a path is.
struct Known {
  absl::btree_map<const VarDecl *, Sources> values = {};
  // The sides of each `?:` that paths took to come here.
  absl::btree_map<const Stmt *, absl::btree_set<bool>> taken = {};

  bool operator==(const Known &other) const = default;
  void Add(const Known &other) {
    for (const auto &[var, sources] : other.values) {
      values[var].insert(sources.begin(), sources.end());
    }
    for (const auto &[choice, sides] : other.taken) {
      taken[choice].insert(sides.begin(), sides.end());
    }
  }
};

// What a condition asks of a value: whether it is anything but 0, or whether it
// is an error; and whether it says so by not holding.
struct Question {
  const Expr *absl_nonnull of;
  bool of_error = false;
  bool negated = false;
};

// What the kernel turns an error into a pointer by, and back: the same error.
constexpr auto kKeepTheError = std::to_array<std::string_view>(
    {"ERR_CAST", "ERR_PTR", "PTR_ERR", "PTR_ERR_OR_ZERO", "__builtin_expect"});

constexpr std::string_view kWhat = "what ";  // `what G returns`

bool IsCallOf(const Expr *absl_nonnull e, std::string_view name) {
  const clang::FunctionDecl *callee = CalleeOf(e);
  return callee != nullptr && NameOf(callee) == name;
}

// Whether `cast` may make another number of the one that it is given. A pointer
// that is an error is below 0.
bool ChangesNumber(const clang::CastExpr &cast,
                   const clang::ASTContext &context) {
  switch (cast.getCastKind()) {
    case clang::CK_IntegralToBoolean:
    case clang::CK_PointerToBoolean:
      return true;
    case clang::CK_IntegralCast:
    case clang::CK_IntegralToPointer:
    case clang::CK_PointerToIntegral:
      break;
    default:
      return false;
  }
  auto is_signed = [](clang::QualType type) {
    return type->isPointerType() || type->isSignedIntegerOrEnumerationType();
  };
  clang::QualType from = cast.getSubExpr()->getType();
  clang::QualType to = cast.getType();
  uint64_t had = context.getTypeSize(from);
  uint64_t has = context.getTypeSize(to);
  return is_signed(from) == is_signed(to) ? has < had
                                          : is_signed(from) || has <= had;
}

// What has the value of `e`, or the error that it is; null where that is `e`.
const Expr *absl_nullable Within(const Expr *absl_nonnull e,
                                 const clang::ASTContext &context) {
  if (const auto *cast = llvm::dyn_cast<clang::CastExpr>(e)) {
    return ChangesNumber(*cast, context) ? nullptr : cast->getSubExpr();
  }
  const clang::FunctionDecl *callee = CalleeOf(e);
  if (callee != nullptr && absl::c_contains(kKeepTheError, NameOf(callee))) {
    return llvm::cast<clang::CallExpr>(e)->getArg(0);
  }
  const auto *both = llvm::dyn_cast<clang::BinaryOperator>(e);
  if (both == nullptr || (both->getOpcode() != clang::BO_Comma &&
                          both->getOpcode() != clang::BO_Assign)) {
    return nullptr;
  }
  // An assignment has run, so a variable has the value already.
  return both->getOpcode() == clang::BO_Assign &&
                 NamedVariable(both->getLHS()) != nullptr
             ? both->getLHS()
             : both->getRHS();
}

// `e` past what leaves its value, or the error that it is.
const Expr *absl_nonnull Bare(const Expr *absl_nonnull e,
                              const clang::ASTContext &context) {
  e = e->IgnoreParens();
  while (const Expr *within = Within(e, context)) {
    e = within->IgnoreParens();
  }
  return e;
}

// `n` made a `type`.
llvm::APSInt Made(const llvm::APSInt &n, clang::QualType type,
                  const clang::ASTContext &context) {
  if (type->isBooleanType()) {
    return llvm::APSInt::get(n.isZero() ? 0 : 1);
  }
  if (!type->isIntegralOrEnumerationType()) {
    return n;
  }
  llvm::APSInt made =
      n.extOrTrunc(static_cast<unsigned>(context.getTypeSize(type)));
  made.setIsSigned(type->isSignedIntegerOrEnumerationType());
  return made;
}

// What `one` is once it is made each of `types`, the last of them first.
Source MadeEach(Source one, const std::vector<clang::QualType> &types,
                const clang::ASTContext &context) {
  one.no_error = one.no_error && types.empty();
  if (one.number.has_value()) {
    llvm::APSInt made = llvm::APSInt::get(*one.number);
    for (clang::QualType type : std::views::reverse(types)) {
      made = Made(made, type, context);
    }
    one.number = made.tryExtValue();
    // As an unsigned number, where it is too large for another.
    one.text = one.number.has_value() ? "" : absl::StrCat(made.getZExtValue());
  }
  return one;
}

Question AskedBy(const Expr *absl_nonnull condition,
                 const clang::ASTContext &context) {
  Question asked = {.of = Bare(condition, context)};
  for (const auto *no = llvm::dyn_cast<clang::UnaryOperator>(asked.of);
       no != nullptr && no->getOpcode() == clang::UO_LNot;
       no = llvm::dyn_cast<clang::UnaryOperator>(asked.of)) {
    asked.negated = !asked.negated;
    asked.of = Bare(no->getSubExpr(), context);
  }
  const auto *less = llvm::dyn_cast<clang::BinaryOperator>(asked.of);
  Expr::EvalResult than;
  if (IsCallOf(asked.of, "IS_ERR")) {
    asked.of_error = true;
    asked.of = Bare(llvm::cast<clang::CallExpr>(asked.of)->getArg(0), context);
  } else if (less != nullptr && less->getOpcode() == clang::BO_LT &&
             less->getLHS()->getType()->isSignedIntegerType() &&
             less->getRHS()->EvaluateAsInt(than, context) &&
             than.Val.getInt().isZero()) {
    asked.of_error = true;
    asked.of = Bare(less->getLHS(), context);
  }
  return asked;
}

// Those of `all` of which the answer may be `yes`.
Sources Left(const Sources &all, const Question &asked, bool yes) {
  Sources left;
  for (const Source &one : all) {
    if (one.number.has_value()) {
      if ((asked.of_error ? *one.number < 0 : *one.number != 0) == yes) {
        left.insert(one);
      }
    } else if (!asked.of_error) {
      left.insert(yes ? one : Source{.number = 0});
    } else if (!yes) {
      left.insert({.text = one.text,
                   .no_error = true,
                   .never_below_0 = one.never_below_0});
    } else if (!one.no_error) {
      left.insert(one);
    }
  }
  return left;
}

class Walk {
 public:
  // Of the paths that take none of `but`, each up to the first of `steps`.
  Walk(const FuseFunction &f, const Paths &paths,
       std::span<const RefusingSide> but,
       const absl::flat_hash_set<const Stmt *> &steps)
      : context_(f.decl->getASTContext()),
        paths_(paths),
        returns_nothing_(f.decl->getReturnType()->isVoidType()),
        cfg_(CfgOf(*f.decl)),
        steps_(steps) {
    for (const Stmt *absl_nonnull s : f.stmts) {
      NoteChange(s);
    }
    for (const clang::ParmVarDecl *absl_nonnull given : f.decl->parameters()) {
      if (!changed_.contains(given)) {
        given_.values[given] = {
            {.text = absl::StrCat("`", given->getName().str(), "`"),
             .never_below_0 = given->getType()->isUnsignedIntegerType()}};
      }
    }
    for (const CFGBlock *absl_nonnull block : *cfg_) {
      ended_[block->getTerminatorStmt()] = block;
    }
    for (const auto &[branch, block] : ended_) {
      NoteChoice(branch, *block);
    }
    for (const RefusingSide &side : but) {
      BanSide(side);
    }
    in_ = RunFrom(cfg_->getEntry(), given_);
  }

  Refusals Found() const {
    Refusals found;
    for (const auto &[block, known] : in_) {
      Known at = known;
      for (const clang::CFGElement &element : *block) {
        const Stmt *s = element.castAs<clang::CFGStmt>().getStmt();
        Step(*s, at);
        found.does.merge(paths_.MayDo(*s));
        AddStored(*s, at, found);
        if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
            call != nullptr && returns_nothing_) {
          AddHanded(*call, at, found);
        }
        const auto *end = llvm::dyn_cast<clang::ReturnStmt>(s);
        if (end != nullptr && end->getRetValue() != nullptr) {
          AddReturned(*end->getRetValue(), at, found);
        }
      }
    }
    return found;
  }

  std::vector<GivenUp> GivenUps() const {
    std::vector<GivenUp> found;
    absl::flat_hash_set<const CFGBlock *> come = ComeToAStep();
    for (const auto &[block, known] : in_) {
      if (!come.contains(block) || HasAStep(*block)) {
        continue;
      }
      Known at = Past(*block, known);
      for (unsigned edge = 0; edge < block->succ_size(); ++edge) {
        const CFGBlock *next = NextOf(*block, edge);
        if (next == nullptr || come.contains(next)) {
          continue;
        }
        if (std::optional<Known> then = Along(*block, edge, at)) {
          found.push_back(SideOf(*block, edge, *next));
          AddEnds(RunFrom(*next, *then), found.back());
        }
      }
    }
    return found;
  }

 private:
  // What is known where a path comes to each block.
  using In = absl::flat_hash_map<const CFGBlock *, Known>;

  bool HasAStep(const CFGBlock &block) const {
    return absl::c_any_of(block, [&](const clang::CFGElement &element) {
      return steps_.contains(element.castAs<clang::CFGStmt>().getStmt());
    });
  }

  // The blocks that a path may come to a step from.
  absl::flat_hash_set<const CFGBlock *> ComeToAStep() const {
    absl::flat_hash_set<const CFGBlock *> come;
    for (bool grew = true; grew;) {
      grew = false;
      for (const CFGBlock *absl_nonnull block : *cfg_) {
        bool comes = HasAStep(*block);
        for (unsigned edge = 0; edge < block->succ_size(); ++edge) {
          comes = comes || come.contains(NextOf(*block, edge));
        }
        grew = (comes && come.insert(block).second) || grew;
      }
    }
    return come;
  }

  // The `edge` of `block`, which leads to `next`, as its condition has it.
  static GivenUp SideOf(const CFGBlock &block, unsigned edge,
                        const CFGBlock &next) {
    const auto *choice =
        llvm::dyn_cast_or_null<clang::SwitchStmt>(block.getTerminatorStmt());
    if (choice == nullptr) {
      return {.asks = block.getLastCondition(),
              .holds = edge == 0,
              .is_switch = false,
              .of = nullptr};
    }
    return {.asks = choice->getCond(),
            .holds = true,
            .is_switch = true,
            .of = llvm::dyn_cast_or_null<clang::CaseStmt>(next.getLabel())};
  }

  // Gives `side` what the paths of `in` return.
  void AddEnds(const In &in, GivenUp &side) const {
    for (const auto &[block, known] : in) {
      Known at = known;
      for (const clang::CFGElement &element : *block) {
        const Stmt *s = element.castAs<clang::CFGStmt>().getStmt();
        Step(*s, at);
        const auto *end = llvm::dyn_cast<clang::ReturnStmt>(s);
        if (end == nullptr || end->getRetValue() == nullptr) {
          continue;
        }
        for (const Source &one : ValueOf(*end->getRetValue(), at)) {
          if (one.number.has_value()) {
            side.returns.insert(*one.number);
          } else {
            side.gives.insert(one.text);
          }
        }
      }
    }
  }

  // A variable that something else than `=` changes may be anything.
  void NoteChange(const Stmt *absl_nonnull s) {
    const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s);
    const auto *assign = llvm::dyn_cast<clang::CompoundAssignOperator>(s);
    if (unary != nullptr && (unary->getOpcode() == clang::UO_AddrOf ||
                             unary->isIncrementDecrementOp())) {
      changed_.insert(NamedVariable(unary->getSubExpr()));
    } else if (assign != nullptr) {
      changed_.insert(NamedVariable(assign->getLHS()));
    } else if (const auto *assembly = llvm::dyn_cast<clang::GCCAsmStmt>(s)) {
      for (const Expr *absl_nonnull output : assembly->outputs()) {
        changed_.insert(NamedVariable(output));
      }
    }
  }

  // The variable whose value `e` is; null for one that is not followed.
  const VarDecl *absl_nullable Followed(const Expr *absl_nonnull e) const {
    const Expr *bare = Bare(e, context_);
    const VarDecl *var =
        llvm::isa<clang::CastExpr>(bare) ? nullptr : NamedVariable(bare);
    return var != nullptr && var->hasLocalStorage() && !changed_.contains(var)
               ? var
               : nullptr;
  }

  // What a value may be that is no variable's and no choice's.
  Source SourceOf(const Expr &e) const {
    Expr::EvalResult result;
    if (e.EvaluateAsInt(result, context_)) {
      if (std::optional<int64_t> n = result.Val.getInt().tryExtValue()) {
        return {.number = n};
      }
    }
    const clang::FunctionDecl *callee = CalleeOf(&e);
    return {.text = callee == nullptr
                        ? WrittenAs(e, context_)
                        : absl::StrCat(kWhat, NameOf(callee), " returns"),
            .never_below_0 = e.getType()->isUnsignedIntegerType() ||
                             e.isKnownToHaveBooleanValue()};
  }

  // What a value may come from, what a path asked of it, and what it is made
  // then, the last first.
  struct Part {
    const Expr *absl_nonnull e;
    std::optional<Question> asked = {};
    std::vector<clang::QualType> made = {};
  };

  Sources ValueOf(const Expr &value, const Known &known) const {
    Sources all;
    std::vector<Part> work = {{.e = &value}};
    while (!work.empty()) {
      Part part = std::move(work.back());
      work.pop_back();
      const Expr *e = Bare(part.e, context_);
      if (const auto *cast = llvm::dyn_cast<clang::CastExpr>(e)) {
        part.e = cast->getSubExpr();
        part.made.push_back(cast->getType());
        work.push_back(std::move(part));
        continue;
      }
      if (const auto *choice =
              llvm::dyn_cast<clang::AbstractConditionalOperator>(e)) {
        AddSides(*choice, known, part.made, work);
        continue;
      }
      const VarDecl *var = Followed(e);
      auto it = known.values.find(var);
      Sources one = var != nullptr && it != known.values.end()
                        ? it->second
                        : Sources{SourceOf(*e)};
      // `x ? x : y`, and `x ?: y`: where x is not 0.
      one = part.asked.has_value()
                ? Left(one, *part.asked, !part.asked->negated)
                : std::move(one);
      for (const Source &source : one) {
        all.insert(MadeEach(source, part.made, context_));
      }
    }
    return all;
  }

  // Adds the sides of `choice` that a path took, each of which is `made`.
  void AddSides(const clang::AbstractConditionalOperator &choice,
                const Known &known, const std::vector<clang::QualType> &made,
                std::vector<Part> &work) const {
    // Each path to here took one.
    const absl::btree_set<bool> &took = known.taken.at(&choice);
    const auto *either =
        llvm::dyn_cast<clang::BinaryConditionalOperator>(&choice);
    const Expr *condition =
        either == nullptr ? choice.getCond() : either->getCommon();
    const Expr *then = either == nullptr ? choice.getTrueExpr() : condition;
    if (took.contains(true)) {
      Question asked = AskedBy(condition, context_);
      // Whatever it is made then.
      const VarDecl *var = Followed(then->IgnoreParenCasts());
      bool is_same = var != nullptr && Followed(asked.of) == var;
      work.push_back({.e = then,
                      .asked = is_same ? std::optional(asked) : std::nullopt,
                      .made = made});
    }
    if (took.contains(false)) {
      work.push_back({.e = choice.getFalseExpr(), .made = made});
    }
  }

  void Store(const VarDecl *absl_nullable var, const Expr &value,
             Known &known) const {
    if (var != nullptr) {
      known.values[var] = ValueOf(value, known);
    }
  }

  void Step(const Stmt &s, Known &known) const {
    if (const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(&s);
        assign != nullptr && assign->getOpcode() == clang::BO_Assign) {
      Store(Followed(assign->getLHS()), *assign->getRHS(), known);
    }
    const auto *declared = llvm::dyn_cast<clang::DeclStmt>(&s);
    if (declared == nullptr) {
      return;
    }
    // Clang's CFG has a statement for each variable, and none for a type.
    const auto *var = llvm::cast<VarDecl>(declared->getSingleDecl());
    if (var->hasLocalStorage() && var->hasInit() && !changed_.contains(var)) {
      Store(var, *var->getInit(), known);
    }
  }

  // What goes where the `side` of `block` does: that edge, and those by which a
  // part of its condition with && or ||, which ends a block too, leads there.
  std::vector<Edge> EdgesTo(const CFGBlock &block, unsigned side) const {
    const CFGBlock *to = NextOf(block, side);
    std::vector<Edge> edges = {{&block, to}};
    Statements parts;
    parts.TraverseStmt(const_cast<Stmt *>(block.getTerminatorCondition()));
    for (const Stmt *absl_nonnull part : parts.all) {
      const auto *both = llvm::dyn_cast<clang::BinaryOperator>(part);
      // None for what C only takes the size of.
      if (auto it = ended_.find(part);
          both != nullptr && both->isLogicalOp() && it != ended_.end()) {
        edges.emplace_back(it->second, to);
      }
    }
    return edges;
  }

  // Notes the sides of `branch`, which ends `block`, if it is a `?:`.
  void NoteChoice(const Stmt *absl_nullable branch, const CFGBlock &block) {
    if (llvm::isa_and_present<clang::AbstractConditionalOperator>(branch)) {
      for (unsigned side : {0U, 1U}) {
        for (const Edge &edge : EdgesTo(block, side)) {
          takes_[edge] = {branch, side == 0};
        }
      }
    }
  }

  // Notes the edges that `side` begins with.
  void BanSide(const RefusingSide &side) {
    std::vector<Edge> edges = EdgesTo(*ended_.at(side.branch), side.edge);
    banned_.insert(edges.begin(), edges.end());
  }

  // What is known on the `edge` of `block`; none where no path goes there.
  std::optional<Known> Along(const CFGBlock &block, unsigned edge,
                             Known known) const {
    constexpr unsigned kTwo = 2;  // the first is taken when it holds
    const Stmt *branch = block.getTerminatorStmt();
    const Expr *condition = block.getLastCondition();
    if (auto it = takes_.find({&block, NextOf(block, edge)});
        it != takes_.end()) {
      known.taken[it->second.first] = {it->second.second};
    }
    if (branch == nullptr || condition == nullptr ||
        block.succ_size() != kTwo || llvm::isa<clang::SwitchStmt>(branch)) {
      return known;
    }
    bool holds = edge == 0;
    Question asked = AskedBy(condition, context_);
    bool yes = holds != asked.negated;
    Sources left = Left(ValueOf(*asked.of, known), asked, yes);
    if (left.empty()) {
      return std::nullopt;
    }
    if (const VarDecl *var = Followed(asked.of)) {
      known.values[var] = std::move(left);
    }
    return known;
  }

  // `known` of the start of `block`, at its end.
  Known Past(const CFGBlock &block, Known known) const {
    for (const clang::CFGElement &element : block) {
      Step(*element.castAs<clang::CFGStmt>().getStmt(), known);
    }
    return known;
  }

  In RunFrom(const CFGBlock &start, const Known &known) const {
    In in;
    in.try_emplace(&start, known);
    std::vector<const CFGBlock *> work = {&start};
    while (!work.empty()) {
      const CFGBlock &block = *work.back();
      work.pop_back();
      if (HasAStep(block)) {
        continue;
      }
      Known at = Past(block, in.at(&block));
      for (unsigned edge = 0; edge < block.succ_size(); ++edge) {
        const CFGBlock *next = NextOf(block, edge);
        if (next == nullptr || banned_.contains({&block, next})) {
          continue;
        }
        std::optional<Known> then = Along(block, edge, at);
        if (then.has_value() && Comes(*next, *then, in)) {
          work.push_back(next);
        }
      }
    }
    return in;
  }

  // Takes a path that knows `then` to `next`. Whether that is new in `in`.
  static bool Comes(const CFGBlock &next, const Known &then, In &in) {
    auto [it, added] = in.try_emplace(&next, then);
    Known before = it->second;
    it->second.Add(then);
    return added || it->second != before;
  }

  // One of two numbers that are no errors may refuse too: a 0 of what says
  // whether something holds, or a VM_FAULT_SIGBUS.
  void AddReturned(const Expr &value, const Known &known,
                   Refusals &found) const {
    for (const Source &one : ValueOf(value, known)) {
      if (one.number.has_value()) {
        found.returns.insert(*one.number);
      } else {
        found.gives.insert(TextOf(one));
      }
    }
  }

  std::string TextOf(const Source &one) const {
    return one.number.has_value()
               ? paths_.errors().TextOf(*one.number)
               : absl::StrCat(one.text,
                              one.no_error ? " where that is no error" : "");
  }

  // Whether a field that is a `type` has an error once it has `one`: any number
  // below 0, or a pointer that a function gave. A `long long` is a position, a
  // size or a time.
  static bool MayBeAnError(const Source &one, clang::QualType type) {
    if (one.number.has_value()) {
      return *one.number < 0;
    }
    if (type->isPointerType()) {
      return !one.no_error && absl::StartsWith(one.text, kWhat);
    }
    return !one.no_error && !one.never_below_0 && type->isSignedIntegerType() &&
           !type->isSpecificBuiltinType(clang::BuiltinType::LongLong);
  }

  // Adds what `s` stores but in a variable that is or may be an error.
  void AddStored(const Stmt &s, const Known &known, Refusals &found) const {
    const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(&s);
    if (assign == nullptr || assign->getOpcode() != clang::BO_Assign ||
        NamedVariable(assign->getLHS()) != nullptr) {
      return;
    }
    std::string field = NameOfLvalue(assign->getLHS());
    if (field.empty()) {
      field = WrittenAs(*assign->getLHS(), context_);
    }
    for (const Source &one : ValueOf(*assign->getRHS(), known)) {
      if (MayBeAnError(one, assign->getLHS()->getType())) {
        found.stores[field].insert(TextOf(one));
      }
    }
  }

  // A function that returns nothing refuses by the error that it hands on, as
  // Paths has it: a constant.
  void AddHanded(const clang::CallExpr &call, const Known &known,
                 Refusals &found) const {
    const clang::FunctionDecl *callee = CalleeOf(&call);
    for (const Expr *absl_nonnull argument : call.arguments()) {
      auto it = known.values.find(Followed(argument->IgnoreParenCasts()));
      if (callee == nullptr || it == known.values.end()) {
        continue;
      }
      for (const Source &one : it->second) {
        // -1 is a position that is not known, or a length.
        if (one.number.has_value() && *one.number < -1) {
          found.does.insert(
              {.kind = Mark::Kind::kGivesAnError,
               .of = absl::StrCat(NameOf(callee), " ",
                                  paths_.errors().TextOf(*one.number))});
        }
      }
    }
  }

  clang::ASTContext &context_;
  const Paths &paths_;
  bool returns_nothing_;
  absl_nonnull std::unique_ptr<clang::CFG> cfg_;
  const absl::flat_hash_set<const Stmt *> &steps_;
  absl::flat_hash_set<const VarDecl *> changed_;
  Known given_;  // at its start
  // The block that each branch ends.
  absl::flat_hash_map<const Stmt *, const CFGBlock *> ended_;
  // The side of a `?:` that each edge to it takes.
  absl::flat_hash_map<Edge, std::pair<const Stmt *, bool>> takes_;
  absl::flat_hash_set<Edge> banned_;
  In in_;
};

}  // namespace

Refusals RefusalsBut(const FuseFunction &f, const Paths &paths,
                     std::span<const RefusingSide> but) {
  absl::flat_hash_set<const Stmt *> none;
  Refusals found = Walk(f, paths, but, none).Found();
  // The one number that a function returns where it does not refuse says
  // nothing; but where it may return something else, that may be the answer and
  // the number a refusal, as VM_FAULT_SIGBUS is.
  if (found.gives.empty() &&
      absl::c_count_if(found.returns, [](int64_t n) { return n >= 0; }) == 1) {
    absl::erase_if(found.returns, [](int64_t n) { return n >= 0; });
  }
  return found;
}

std::vector<GivenUp> GivenUpBefore(
    const FuseFunction &f, const Paths &paths,
    const absl::flat_hash_set<const Stmt *> &steps) {
  return Walk(f, paths, {}, steps).GivenUps();
}

}  // namespace dcfs
