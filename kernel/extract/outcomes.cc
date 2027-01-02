// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/outcomes.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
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
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "absl/types/optional_ref.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/iterator_range.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::Expr;
using clang::Stmt;
using clang::VarDecl;

constexpr int64_t kLastErrno = 511;  // what fuse_dev_do_write takes for one

bool IsError(int64_t value) { return value < 0 && value >= -kLastErrno; }

// `e` past what keeps its value (parentheses, a cast, __builtin_expect,
// ERR_PTR, whose pointer is an error's number, and a comma, whose value is
// its right side), with the signs on it.
struct Signed {
  const Expr *absl_nonnull e;
  std::vector<clang::UnaryOperatorKind> signs = {};  // the outermost first
};

Signed PastSigns(const Expr *absl_nonnull e) {
  constexpr auto kGiveTheirFirst =
      std::to_array<std::string_view>({"__builtin_expect", "ERR_PTR"});
  Signed at = {.e = e};
  for (;;) {
    at.e = at.e->IgnoreParens();
    const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(at.e);
    const auto *cast = llvm::dyn_cast<clang::CastExpr>(at.e);
    const clang::FunctionDecl *callee = CalleeOf(at.e);
    if (unary != nullptr && (unary->getOpcode() == clang::UO_LNot ||
                             unary->getOpcode() == clang::UO_Minus)) {
      at.signs.push_back(unary->getOpcode());
      at.e = unary->getSubExpr();
    } else if (cast != nullptr) {
      if (cast->getCastKind() == clang::CK_IntegralToBoolean) {
        at.signs.insert(at.signs.end(), 2, clang::UO_LNot);
      }
      at.e = cast->getSubExpr();
    } else if (callee != nullptr &&
               absl::c_contains(kGiveTheirFirst, NameOf(callee))) {
      at.e = llvm::cast<clang::CallExpr>(at.e)->getArg(0);
    } else if (const auto *comma = llvm::dyn_cast<clang::BinaryOperator>(at.e);
               comma != nullptr && comma->getOpcode() == clang::BO_Comma) {
      // C11 6.5.17p2: the value of a comma is the value of its right side.
      at.e = comma->getRHS();
    } else {
      return at;
    }
  }
}

// The refusal that `s` is by itself, whatever a path knows; none for none.
std::optional<Mark::Kind> RefusalBy(const Stmt *absl_nonnull s) {
  if (const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
      assign != nullptr && assign->isAssignmentOp()) {
    const auto *member =
        llvm::dyn_cast<clang::MemberExpr>(assign->getLHS()->IgnoreParens());
    return member != nullptr && FieldOf(member)->getName() == "conn_error"
               ? std::optional(Mark::Kind::kConnectionFailed)
               : std::nullopt;
  }
  const clang::FunctionDecl *callee = CalleeOf(s);
  std::string_view name = callee == nullptr ? "" : NameOf(callee);
  if (name == "fuse_make_bad") {
    return Mark::Kind::kBadInode;
  }
  // Until 7.1, and from 7.2 on.
  return name == "fuse_abort_conn" || name == "fuse_chan_abort"
             ? std::optional(Mark::Kind::kConnectionAborted)
             : std::nullopt;
}

// Whether `s` is `if (!VAR) return;`.
bool LeavesWithout(const VarDecl *absl_nonnull var, const Stmt &s) {
  const auto *asks = llvm::dyn_cast<clang::IfStmt>(&s);
  if (asks == nullptr || asks->getElse() != nullptr) {
    return false;
  }
  const Stmt *then = asks->getThen();
  if (const auto *body = llvm::dyn_cast<clang::CompoundStmt>(then);
      body != nullptr && body->size() == 1) {
    then = body->body_front();
  }
  Signed at = PastSigns(asks->getCond());
  return llvm::isa<clang::ReturnStmt>(then) && NamedVariable(at.e) == var &&
         at.signs == std::vector{clang::UO_LNot};
}

// The variable that `s` keeps in how a wait ended that a signal which kills the
// program ends too, which is 0 where none did; null for anything else.
const VarDecl *absl_nullable KeepsKill(const Stmt &s,
                                       const ASTContext &context) {
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(&s);
  return assign != nullptr && assign->getOpcode() == clang::BO_Assign &&
                 absl::StartsWith(WrittenAs(*assign->getRHS(), context),
                                  "`wait_event_killable(")
             ? NamedVariable(assign->getLHS())
             : nullptr;
}

// Adds to `all` what `body` runs only when the program was killed as it waited:
//   VAR = wait_event_killable(...); if (!VAR) return; ...
// but from a label on, where a path may come that did not wait.
void AddKilled(const clang::CompoundStmt &body, const ASTContext &context,
               absl::flat_hash_set<const Stmt *> &all) {
  const VarDecl *kept = nullptr;
  bool is_killed = false;
  for (const Stmt *s : body.body()) {
    if (!is_killed) {
      is_killed = kept != nullptr && LeavesWithout(kept, *s);
      kept = KeepsKill(*s, context);
      continue;
    }
    Statements parts;
    parts.TraverseStmt(const_cast<Stmt *>(s));
    if (absl::c_any_of(parts.all, [](const Stmt *absl_nonnull part) {
          return llvm::isa<clang::LabelStmt, clang::SwitchCase>(part);
        })) {
      return;
    }
    all.insert(parts.all.begin(), parts.all.end());
  }
}

// What `f` runs only when the program was killed as it waited for an answer: an
// abort there refuses none, as there is none yet.
absl::flat_hash_set<const Stmt *> KilledIn(const FuseFunction &f) {
  absl::flat_hash_set<const Stmt *> all;
  for (const Stmt *s : f.stmts) {
    if (const auto *body = llvm::dyn_cast<clang::CompoundStmt>(s)) {
      AddKilled(*body, f.decl->getASTContext(), all);
    }
  }
  return all;
}

// An inode that only `f` knows.
std::string InodeOf(const clang::FunctionDecl &f) {
  return absl::StrCat("an inode of ", NameOf(&f), "'s");
}

void AddAll(const Marks &from, Marks &to) {
  to.insert(from.begin(), from.end());
}

// Those of `all` that are not in `known`.
Marks Without(const Marks &all, const Marks &known) {
  Marks rest;
  absl::c_set_difference(all, known, std::inserter(rest, rest.end()));
  return rest;
}

Marks InBoth(const Marks &a, const Marks &b) {
  Marks both;
  absl::c_set_intersection(a, b, std::inserter(both, both.end()));
  return both;
}

// What `f` may do by itself.
Marks RefusalsIn(const FuseFunction &f) {
  absl::flat_hash_set<const Stmt *> killed = KilledIn(f);
  Marks all;
  for (const Stmt *s : f.stmts) {
    std::optional<Mark::Kind> refuses = RefusalBy(s);
    if (refuses.has_value() && !killed.contains(s)) {
      all.insert(
          {.kind = *refuses,
           .of = refuses == Mark::Kind::kBadInode ? InodeOf(*f.decl) : ""});
    }
  }
  return all;
}

// More functions than these are what some field is given for each sort of
// request, as fuse_args.end is, and not one of them is for the request at hand.
constexpr size_t kFew = 4;

// What `s` calls that is no function by its name; null for none.
const Expr *absl_nullable CalledByPointer(const Stmt *absl_nonnull s) {
  const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
  return call == nullptr || CalleeOf(s) != nullptr ? nullptr
                                                   : call->getCallee();
}

// The type of what `called`, a pointer, calls.
std::string PointedType(const Expr &called) {
  return called.getType()->getPointeeType().getCanonicalType().getAsString();
}

// What `a` and `b` have the same of.
template <class Key, class Value>
absl::flat_hash_map<Key, Value> SameIn(
    const absl::flat_hash_map<Key, Value> &a,
    const absl::flat_hash_map<Key, Value> &b) {
  absl::flat_hash_map<Key, Value> same;
  for (const auto &[key, value] : a) {
    auto it = b.find(key);
    if (it != b.end() && it->second == value) {
      same.emplace(key, value);
    }
  }
  return same;
}

// Whether `s` is one of the two sorts of `?:`.
bool IsChoice(const Stmt *absl_nullable s) {
  return s != nullptr && llvm::isa<clang::AbstractConditionalOperator>(s);
}

// Whether a path goes from `at`, which may be null, to `to` and not through
// `past`.
bool Reaches(const clang::CFGBlock *absl_nullable at, const clang::CFGBlock &to,
             const clang::CFGBlock &past) {
  std::vector<const clang::CFGBlock *> work = {at};
  absl::flat_hash_set<const clang::CFGBlock *> seen = {&past, nullptr};
  while (!work.empty()) {
    const clang::CFGBlock *block = work.back();
    work.pop_back();
    if (!seen.insert(block).second) {
      continue;
    }
    if (block == &to) {
      return true;
    }
    absl::c_copy(block->succs(), std::back_inserter(work));
  }
  return false;
}

// Whether a path that leaves `from` by its `edge` comes to `to` before it is at
// `from` again.
bool ComesTo(const clang::CFGBlock &from, unsigned edge,
             const clang::CFGBlock &to) {
  return Reaches(NextOf(from, edge), to, from);
}

// Whether a path comes to `to` from one side of `decides` and not from the
// other, and which side that is; none for both, and for a `switch`.
std::optional<bool> SideTo(const clang::CFGBlock &decides,
                           const clang::CFGBlock &to) {
  constexpr unsigned kTwo = 2;  // the first is taken when it holds
  if (decides.succ_size() != kTwo ||
      llvm::isa<clang::SwitchStmt>(decides.getTerminatorStmt())) {
    return std::nullopt;
  }
  bool holds = ComesTo(decides, 0, to);
  return holds != ComesTo(decides, 1, to) ? std::optional(holds) : std::nullopt;
}

// Whether `block` calls a function that the compiler fails at when the call is
// left in what it makes, as BUILD_BUG_ON does in min() and clamp()
// (include/linux/compiler_types.h). A kernel in which such a call is left does
// not build, so no kernel comes there.
bool FailsTheBuild(const clang::CFGBlock &block) {
  return absl::c_any_of(block, [](const clang::CFGElement &element) {
    const clang::FunctionDecl *callee =
        CalleeOf(element.castAs<clang::CFGStmt>().getStmt());
    const auto *attribute =
        callee == nullptr ? nullptr : callee->getAttr<clang::ErrorAttr>();
    return attribute != nullptr && attribute->isError();
  });
}

// Makes each edge to `block` one that no path goes, as Clang does with that of
// an `if (0)`.
void CutOff(clang::CFGBlock &block) {
  using Adjacent = clang::CFGBlock::AdjacentBlock;
  constexpr bool kIsReached = false;
  for (Adjacent &before :
       llvm::make_range(block.pred_begin(), block.pred_end())) {
    clang::CFGBlock *from = before.getReachableBlock();
    if (from == nullptr) {
      continue;
    }
    for (Adjacent &next :
         llvm::make_range(from->succ_begin(), from->succ_end())) {
      if (next.getReachableBlock() == &block) {
        next = Adjacent(&block, kIsReached);
      }
    }
    before = Adjacent(from, kIsReached);
  }
}

}  // namespace

std::unique_ptr<clang::CFG> absl_nonnull CfgOf(const clang::FunctionDecl &f) {
  clang::CFG::BuildOptions build;
  build.setAllAlwaysAdd();
  std::unique_ptr<clang::CFG> cfg =
      clang::CFG::buildCFG(&f, f.getBody(), &f.getASTContext(), build);
  for (clang::CFGBlock *block : *cfg) {
    if (FailsTheBuild(*block)) {
      CutOff(*block);
    }
  }
  return cfg;
}

const clang::CFGBlock *absl_nullable NextOf(const clang::CFGBlock &block,
                                            unsigned edge) {
  const clang::CFGBlock::AdjacentBlock &next =
      *std::next(block.succ_begin(), edge);
  const auto *choice =
      llvm::dyn_cast_or_null<clang::SwitchStmt>(block.getTerminatorStmt());
  const clang::CFGBlock *skipped = next.getPossiblyUnreachableBlock();
  return choice != nullptr && choice->isAllEnumCasesCovered() &&
                 skipped != nullptr
             ? skipped
             : next.getReachableBlock();
}

std::string Mark::Text(bool may) const {
  if (kind == Kind::kByPointer) {
    return absl::StrCat("what ", of, " calls may refuse too");
  }
  if (kind == Kind::kBadInode) {
    return absl::StrCat(of, may ? " may be bad" : " is bad");
  }
  if (kind == Kind::kConnectionFailed) {
    return absl::StrCat("the connection ", may ? "may have" : "has",
                        " an error");
  }
  if (kind == Kind::kConnectionAborted) {
    return absl::StrCat("the connection ", may ? "may be" : "is", " aborted");
  }
  auto [who, what] = std::pair<std::string, std::string>(
      absl::StrSplit(of, absl::MaxSplits(' ', 1)));
  return absl::StrCat(who, may ? " may be given " : " is given ", what);
}

bool Asked::Admits(int64_t value) const {
  bool is = value == than;
  switch (op) {
    case clang::BO_EQ:
      break;
    case clang::BO_NE:
      is = !is;
      break;
    case clang::BO_LT:
      is = value < than;
      break;
    case clang::BO_LE:
      is = value <= than;
      break;
    case clang::BO_GT:
      is = value > than;
      break;
    default:
      is = value >= than;
  }
  return is == holds;
}

bool Outcome::Refuses() const {
  return !marks.empty() ||
         (!goes_on && !returns.empty() && absl::c_all_of(returns, IsError));
}

Paths::Paths(const FuseFunction &f, const ErrorNames &errors,
             const AllPaths &all)
    : errors_(errors),
      all_(all),
      context_(f.decl->getASTContext()),
      returns_nothing_(f.decl->getReturnType()->isVoidType()),
      killed_(KilledIn(f)),
      cfg_(CfgOf(*f.decl)),
      depends_(cfg_.get()) {
  for (clang::CFGBlock *block : *cfg_) {
    for (const clang::CFGElement &element : *block) {
      blocks_.emplace(element.castAs<clang::CFGStmt>().getStmt(), block);
    }
    if (const Stmt *branch = block->getTerminatorStmt()) {
      blocks_.emplace(branch, block);  // where its condition was asked
    }
  }
  for (const Stmt *s : f.stmts) {
    NoteChange(s);
  }
  whole_ = RunFrom(cfg_->getEntry(), {});
}

// Notes the variables that `s` changes.
void Paths::NoteChange(const Stmt *absl_nonnull s) {
  if (const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s);
      unary != nullptr && (unary->getOpcode() == clang::UO_AddrOf ||
                           unary->isIncrementDecrementOp())) {
    changed_.insert(NamedVariable(unary->getSubExpr()));
  }
  if (const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
      assign != nullptr && assign->isAssignmentOp()) {
    assigned_.insert(NamedVariable(assign->getLHS()));
  }
  if (const auto *assembly = llvm::dyn_cast<clang::GCCAsmStmt>(s)) {
    for (const Expr *output : assembly->outputs()) {
      changed_.insert(NamedVariable(output));
    }
  }
}

// What holds on both.
Paths::State Paths::Join(const State &a, const State &b) {
  State both;
  for (const auto &[var, value] : a.values) {
    auto it = b.values.find(var);
    Numbers either =
        it == b.values.end() ? Numbers{} : Either(value, it->second);
    if (!either.empty()) {
      both.values.emplace(var, std::move(either));
    }
  }
  both.taken = SameIn(a.taken, b.taken);
  both.results = SameIn(a.results, b.results);
  both.marks = InBoth(a.marks, b.marks);
  both.may = a.may;
  for (const auto &[call, marks] : b.may) {
    AddAll(marks, both.may[call]);
  }
  for (const Marks *marks : {&a.marks, &b.marks}) {
    if (Marks lost = Without(*marks, both.marks); !lost.empty()) {
      AddAll(lost, both.may[nullptr]);
    }
  }
  return both;
}

// Whether `numbers` are none of them 0, or all; none where that is not known.
std::optional<bool> Paths::TruthOf(const Numbers &numbers) {
  if (numbers.empty()) {
    return std::nullopt;
  }
  bool has_zero = numbers.contains(0);
  return has_zero && numbers.size() > 1 ? std::nullopt
                                        : std::optional(!has_zero);
}

// The two below call one another, as deep as a condition of fs/fuse has an &&
// in an ||. NOLINTBEGIN(misc-no-recursion): the comment above.

// The value of an && or an ||, where what is known of its sides says it.
Paths::Numbers Paths::LogicalValue(const clang::BinaryOperator &both,
                                   const State &state) const {
  bool is_or = both.getOpcode() == clang::BO_LOr;
  std::optional<bool> left = TruthOf(SimpleValue(both.getLHS(), state));
  std::optional<bool> right = TruthOf(SimpleValue(both.getRHS(), state));
  if (left == is_or || right == is_or) {
    return {int64_t{is_or}};
  }
  return left.has_value() && right.has_value() ? Numbers{int64_t{!is_or}}
                                               : Numbers{};
}

// The values of a constant or of a variable, with signs, or of an && or an ||
// of them; none where one may be anything.
Paths::Numbers Paths::SimpleValue(const Expr *absl_nonnull e,
                                  const State &state) const {
  Signed at = PastSigns(e);
  Expr::EvalResult result;
  Numbers numbers;
  if (auto it = state.values.find(NamedVariable(at.e));
      it != state.values.end()) {
    numbers = it->second;
  } else if (const auto *both = llvm::dyn_cast<clang::BinaryOperator>(at.e);
             both != nullptr && both->isLogicalOp()) {
    numbers = LogicalValue(*both, state);
  } else if (at.e->EvaluateAsInt(result, context_)) {
    if (std::optional<int64_t> n = result.Val.getInt().tryExtValue()) {
      numbers = {*n};
    }
  }
  while (!at.signs.empty()) {
    bool negates = at.signs.back() == clang::UO_LNot;
    Numbers with;
    for (int64_t n : numbers) {
      with.insert(negates ? int64_t{n == 0} : -n);
    }
    numbers = std::move(with);
    at.signs.pop_back();
  }
  return numbers;
}

// NOLINTEND(misc-no-recursion)

// The values of `e`: SimpleValue's, or those of each side of a `?:` that the
// path may have taken.
std::vector<Paths::Numbers> Paths::ValuesOf(const Expr *absl_nonnull e,
                                            const State &state) const {
  const Expr *bare = e->IgnoreParenImpCasts();
  for (;;) {
    const auto *comma = llvm::dyn_cast<clang::BinaryOperator>(bare);
    if (comma == nullptr || comma->getOpcode() != clang::BO_Comma) {
      break;
    }
    bare = comma->getRHS()->IgnoreParenImpCasts();
  }
  const auto *choice = llvm::dyn_cast<clang::AbstractConditionalOperator>(bare);
  if (choice == nullptr) {
    return {SimpleValue(e, state)};
  }
  const auto *either = llvm::dyn_cast<clang::BinaryConditionalOperator>(choice);
  const Expr *condition =
      either == nullptr ? choice->getCond() : either->getCommon();
  std::optional<bool> holds = TruthOf(SimpleValue(condition, state));
  if (auto taken = state.taken.find(choice);
      !holds.has_value() && taken != state.taken.end()) {
    holds = taken->second;
  }
  std::vector<Numbers> values;
  if (holds.value_or(true)) {
    values.push_back(SimpleValue(
        either == nullptr ? choice->getTrueExpr() : condition, state));
  }
  if (!holds.value_or(false)) {
    values.push_back(SimpleValue(choice->getFalseExpr(), state));
  }
  return values;
}

// The same as one; none where one may be anything, or there are too many.
Paths::Numbers Paths::ValueOf(const Expr *absl_nonnull e,
                              const State &state) const {
  std::vector<Numbers> values = ValuesOf(e, state);
  return Either(values.front(), values.back());
}

// What is in one of two; none where one may be anything, or for too many.
Paths::Numbers Paths::Either(const Numbers &a, const Numbers &b) {
  // So that a loop which counts comes to an end. No number of the kernel's: a
  // variable of fs/fuse is given fewer constants than this.
  constexpr size_t kMost = 8;
  Numbers both = a;
  both.insert(b.begin(), b.end());
  return a.empty() || b.empty() || both.size() > kMost ? Numbers{} : both;
}

void Paths::Store(const VarDecl *absl_nullable var,
                  const Expr *absl_nonnull value, State &state) const {
  if (!IsTracked(var)) {
    return;
  }
  Numbers numbers = ValueOf(value, state);
  if (numbers.empty()) {
    state.values.erase(var);
  } else {
    state.values[var] = std::move(numbers);
  }
  const Expr *bare = value->IgnoreParenCasts();
  const auto *call = llvm::dyn_cast<clang::CallExpr>(bare);
  if (auto it = state.results.find(NamedVariable(bare));
      it != state.results.end()) {
    call = it->second;
  }
  if (call == nullptr) {
    state.results.erase(var);
  } else {
    state.results[var] = call;
  }
}

void Paths::Assign(const clang::BinaryOperator &assign, State &state) const {
  const VarDecl *var = NamedVariable(assign.getLHS());
  if (std::optional<Mark::Kind> refuses = RefusalBy(&assign)) {
    std::optional<bool> is = TruthOf(ValueOf(assign.getRHS(), state));
    if (is.value_or(true)) {
      (is.has_value() ? state.marks : state.may[nullptr])
          .insert({.kind = *refuses});
    }
  }
  if (assign.getOpcode() == clang::BO_Assign) {
    Store(var, assign.getRHS(), state);
  } else {
    state.values.erase(var);
    state.results.erase(var);
  }
}

void Paths::Declare(const clang::DeclStmt &declared, State &state) const {
  for (const clang::Decl *decl : declared.decls()) {
    // The CFG has the declarations of variables, and no others.
    const auto *var = llvm::cast<VarDecl>(decl);
    if (var->hasInit()) {
      Store(var, var->getInit(), state);
    }
  }
}

Mark Paths::BadInode(const Expr *absl_nonnull inode) const {
  Mark mark = {.kind = Mark::Kind::kBadInode,
               .of = WrittenAs(*inode, context_)};
  const auto *given =
      llvm::dyn_cast_or_null<clang::ParmVarDecl>(NamedVariable(inode));
  if (given != nullptr && !changed_.contains(given) &&
      !assigned_.contains(given)) {
    mark.parameter = given->getFunctionScopeIndex();
  }
  return mark;
}

// What `call` did where it returned what `asked` admits, in the words of its
// caller.
Outcome Paths::MarksOf(const clang::CallExpr &call,
                       absl::optional_ref<const Asked> asked) const {
  const clang::FunctionDecl *callee = CalleeOf(&call);
  if (callee == nullptr) {
    return {.may = all_.MayByPointer(*call.getCallee())};
  }
  Outcome did = all_.MarksWhere(callee, asked);
  for (Marks *marks : {&did.marks, &did.may}) {
    Marks ours;
    for (const Mark &mark : *marks) {
      if (mark.parameter.has_value()) {
        ours.insert(BadInode(call.getArg(*mark.parameter)));
      } else if (absl::StartsWith(mark.of, "`")) {  // as only it knows that
        ours.insert({.kind = mark.kind, .of = InodeOf(*callee)});
      } else {
        ours.insert(mark);
      }
    }
    *marks = std::move(ours);
  }
  return did;
}

// fuse_make_bad's callers refuse an answer by it; and a function that returns
// nothing does by the error that it gives another.
void Paths::Call(const clang::CallExpr &call, State &state) const {
  if (std::optional<Mark::Kind> refuses = RefusalBy(&call);
      refuses.has_value() && !killed_.contains(&call)) {
    state.marks.insert(refuses == Mark::Kind::kBadInode
                           ? BadInode(call.getArg(0))
                           : Mark{.kind = *refuses});
  }
  Outcome did = MarksOf(call, std::nullopt);
  state.marks.merge(did.marks);
  // No condition is on what it did when it ran before.
  if (auto before = state.may.find(&call); before != state.may.end()) {
    Marks past = std::move(before->second);
    state.may.erase(before);
    AddAll(past, state.may[nullptr]);
  }
  if (!did.may.empty()) {
    state.may[&call] = std::move(did.may);
  }
  const clang::FunctionDecl *callee = CalleeOf(&call);
  if (callee == nullptr) {
    return;
  }
  for (const Expr *argument : call.arguments()) {
    auto known = state.values.find(NamedVariable(argument));
    // -1 is a position that is not known, or a length: no error's name.
    if (returns_nothing_ && known != state.values.end() &&
        known->second.size() == 1 && !known->second.contains(-1) &&
        absl::c_all_of(known->second, IsError)) {
      state.marks.insert(
          {.kind = Mark::Kind::kGivesAnError,
           .of = absl::StrCat(NameOf(callee), " ",
                              errors_.TextOf(*known->second.begin()))});
    }
  }
}

// What is known by the side that a path takes at the end of `block`, whose
// condition `holds`, of a function that the condition asks, or whose result it
// does: what it did where it returned that.
void Paths::Ask(const clang::CFGBlock &block, bool holds, State &state) const {
  // The last part that is run of one with && or ||.
  const Expr *asks = block.getLastCondition();
  if (asks == nullptr) {
    return;
  }
  Signed at = PastSigns(asks);
  bool negates = absl::c_count(at.signs, clang::UO_LNot) % 2 != 0;
  Asked asked = {.holds = holds != negates};
  if (const auto *compares = llvm::dyn_cast<clang::BinaryOperator>(at.e);
      compares != nullptr && compares->isComparisonOp()) {
    Numbers than = SimpleValue(compares->getRHS(), state);
    at = PastSigns(compares->getLHS());
    // An error is above each number where it is compared without a sign.
    if (!at.signs.empty() || than.size() != 1 ||
        compares->getLHS()->getType()->isUnsignedIntegerType()) {
      return;
    }
    asked.op = compares->getOpcode();
    asked.than = *than.begin();
  }
  if (const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(at.e);
      assign != nullptr && assign->getOpcode() == clang::BO_Assign) {
    at.e = assign->getLHS();
  }
  const auto *call = llvm::dyn_cast<clang::CallExpr>(at.e);
  if (auto it = state.results.find(NamedVariable(at.e));
      it != state.results.end()) {
    call = it->second;
  }
  if (call == nullptr) {
    return;
  }
  Outcome did = MarksOf(*call, asked);
  AddAll(did.marks, state.marks);
  if (auto may = state.may.find(call); may != state.may.end()) {
    may->second = InBoth(may->second, did.may);
  }
}

Marks Paths::MayDo(const Stmt &s) const {
  Marks may;
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(&s);
  const auto *call = llvm::dyn_cast<clang::CallExpr>(&s);
  std::optional<Mark::Kind> refuses = RefusalBy(&s);
  Expr::EvalResult given;
  if (refuses.has_value() && !killed_.contains(&s) &&
      (assign == nullptr || !assign->getRHS()->EvaluateAsInt(given, context_) ||
       !given.Val.getInt().isZero())) {
    may.insert(refuses == Mark::Kind::kBadInode ? BadInode(call->getArg(0))
                                                : Mark{.kind = *refuses});
  }
  if (call != nullptr) {
    Outcome did = MarksOf(*call, std::nullopt);
    may.merge(did.marks);
    may.merge(did.may);
  }
  return may;
}

// The end of a path that is in `state` and returns `values`.
Paths::End Paths::EndAt(Numbers values, const State &state) {
  Marks may;
  for (const auto &[call, marks] : state.may) {
    AddAll(marks, may);
  }
  return {.values = std::move(values),
          .marks = state.marks,
          .may = Without(may, state.marks)};
}

// Runs `s`, one step of a block: its parts have run.
void Paths::Step(const Stmt *absl_nonnull s, State &state,
                 std::vector<End> &ends) const {
  const auto *binary = llvm::dyn_cast<clang::BinaryOperator>(s);
  if (binary != nullptr && binary->isAssignmentOp()) {
    Assign(*binary, state);
  }
  if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s)) {
    Declare(*declared, state);
  }
  if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s)) {
    Call(*call, state);
  }
  if (const auto *end = llvm::dyn_cast<clang::ReturnStmt>(s)) {
    const Expr *value = end->getRetValue();
    if (value == nullptr) {
      ends.push_back(EndAt({}, state));
      return;
    }
    for (Numbers &each : ValuesOf(value, state)) {
      ends.push_back(EndAt(std::move(each), state));
    }
  }
}

// Whether a path may leave `from` by its `edge`: not by one its condition,
// which is known, does not choose.
bool Paths::MayGo(const clang::CFGBlock &from, unsigned edge,
                  const State &state) const {
  const auto *condition =
      llvm::dyn_cast_or_null<Expr>(from.getTerminatorCondition());
  constexpr unsigned kTwo = 2;  // the first is taken when it holds
  if (condition == nullptr || from.succ_size() != kTwo ||
      llvm::isa_and_nonnull<clang::SwitchStmt>(from.getTerminatorStmt())) {
    return true;
  }
  std::optional<bool> holds = TruthOf(ValueOf(condition, state));
  return !holds.has_value() || *holds == (edge == 0);
}

// The state after `block`, with the returns in it added to `ends`.
Paths::State Paths::Through(const clang::CFGBlock &block, State state,
                            std::vector<End> &ends) const {
  for (const clang::CFGElement &element : block) {
    Step(element.castAs<clang::CFGStmt>().getStmt(), state, ends);
  }
  return state;
}

// The state of a path that leaves `block`, after which it is `at`, by its
// `edge`; none where none does.
std::optional<Paths::State> Paths::Along(const clang::CFGBlock &block,
                                         unsigned edge, State at) const {
  if (!MayGo(block, edge, at)) {
    return std::nullopt;
  }
  if (const Stmt *decides = block.getTerminatorStmt(); IsChoice(decides)) {
    at.taken[decides] = edge == 0;
  }
  constexpr unsigned kTwo = 2;  // the first is taken when it holds
  if (block.succ_size() == kTwo &&
      !llvm::isa_and_nonnull<clang::SwitchStmt>(block.getTerminatorStmt())) {
    Ask(block, edge == 0, at);
  }
  return at;
}

// Takes `at`, the state after `block`, to each block that may be next, which is
// added to `work` when less is known there now.
void Paths::Follow(const clang::CFGBlock &block, const State &at, Run &run,
                   std::vector<const clang::CFGBlock *> &work) const {
  unsigned edge = 0;
  for (const clang::CFGBlock *next : block.succs()) {
    std::optional<State> then = Along(block, edge++, at);
    if (next == nullptr || !then.has_value()) {
      continue;
    }
    auto [it, added] = run.in.try_emplace(next, *then);
    State joined = Join(it->second, *then);
    if (added || joined != it->second) {
      it->second = std::move(joined);
      work.push_back(next);
    }
  }
}

// Every path that starts at `start` in `state`. One that comes to the end of
// the function with no `return` may do anything.
Paths::Run Paths::RunFrom(const clang::CFGBlock &start, State state) const {
  Run run = {.in = {{&start, std::move(state)}}};
  std::vector<const clang::CFGBlock *> work = {&start};
  while (!work.empty()) {
    const clang::CFGBlock &block = *work.back();
    work.pop_back();
    std::vector<End> ends;  // those of a block are counted once, below
    Follow(block, Through(block, run.in.at(&block), ends), run, work);
  }
  for (const clang::CFGBlock *block : *cfg_) {
    auto in = run.in.find(block);
    if (in == run.in.end()) {
      continue;
    }
    size_t before = run.ends.size();
    State at = Through(*block, in->second, run.ends);
    if (run.ends.size() == before &&
        absl::c_linear_search(block->succs(), &cfg_->getExit())) {
      run.ends.push_back(EndAt({}, at));
    }
  }
  return run;
}

// The state of the paths that go at once from `block`, which they come to in
// `in`, to `target`; none where none does.
std::optional<Paths::State> Paths::Into(const clang::CFGBlock &target,
                                        const clang::CFGBlock &block,
                                        const State &in) const {
  std::vector<End> ends;
  State at = Through(block, in, ends);
  std::optional<State> state;
  unsigned edge = 0;
  for (const clang::CFGBlock *next : block.succs()) {
    std::optional<State> then = Along(block, edge++, at);
    if (then.has_value() && next == &target) {
      state = state.has_value() ? Join(*state, *then) : *then;
    }
  }
  return state;
}

// What is known where the paths come to `target` from the condition of
// `branch`, by any of its parts; none where there is no such path.
std::optional<Paths::State> Paths::StateAt(const clang::CFGBlock &target,
                                           const Stmt &branch) const {
  Statements parts;
  if (const auto *when = llvm::dyn_cast<clang::IfStmt>(&branch)) {
    parts.TraverseStmt(when->getCond());
  } else if (const auto *choice =
                 llvm::dyn_cast<clang::AbstractConditionalOperator>(&branch)) {
    parts.TraverseStmt(choice->getCond());
  }
  std::optional<State> state;
  for (const clang::CFGBlock *block : *cfg_) {
    const Stmt *decides = block->getTerminatorStmt();
    auto in = whole_.in.find(block);
    // A part of a condition ends a block too, as `&&` does.
    if (in == whole_.in.end() ||
        (decides != &branch && !absl::c_linear_search(parts.all, decides))) {
      continue;
    }
    if (std::optional<State> then = Into(target, *block, in->second)) {
      state = state.has_value() ? Join(*state, *then) : *then;
    }
  }
  return state;
}

std::optional<Outcome> Paths::OutcomeFrom(const clang::CFGBlock &start,
                                          std::optional<State> state) const {
  if (!state.has_value()) {
    return std::nullopt;
  }
  return OutcomeOf(RunFrom(start, *std::move(state)).ends);
}

Outcome Paths::OutcomeOf(const std::vector<End> &ends) {
  Outcome outcome;
  if (!ends.empty()) {
    outcome.marks = ends.front().marks;
  }
  for (const End &end : ends) {
    outcome.returns.insert(end.values.begin(), end.values.end());
    outcome.goes_on = outcome.goes_on || end.values.empty();
    outcome.marks = InBoth(outcome.marks, end.marks);
    AddAll(end.marks, outcome.may);
    AddAll(end.may, outcome.may);
  }
  outcome.may = Without(outcome.may, outcome.marks);
  // One that never returns.
  outcome.goes_on = outcome.goes_on || ends.empty();
  return outcome;
}

Outcome Paths::MarksWhere(absl::optional_ref<const Asked> asked) const {
  std::optional<Marks> common;
  Marks any;
  for (const End &end : whole_.ends) {
    if (asked.has_value() && !end.values.empty() &&
        absl::c_none_of(end.values,
                        [&](int64_t n) { return asked->Admits(n); })) {
      continue;
    }
    common = common.has_value() ? InBoth(*common, end.marks) : end.marks;
    AddAll(end.marks, any);
    AddAll(end.may, any);
  }
  Outcome did = {.marks = std::move(common).value_or(Marks{})};
  did.may = Without(any, did.marks);
  // What it gives another is no more than what its caller sees it return.
  for (Marks *marks : {&did.marks, &did.may}) {
    absl::erase_if(*marks, [](const Mark &mark) {
      return mark.kind == Mark::Kind::kGivesAnError;
    });
  }
  return did;
}

void AllPaths::AddPointed(const std::vector<const Stmt *> &stmts) {
  absl::flat_hash_set<const Stmt *> called;
  // A call comes before what it calls.
  for (const Stmt *s : stmts) {
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s)) {
      called.insert(call->getCallee()->IgnoreParenImpCasts());
    }
    const auto *names = llvm::dyn_cast<clang::DeclRefExpr>(s);
    const FuseFunction *ours =
        names == nullptr || called.contains(names)
            ? nullptr
            : program_.Ours(
                  llvm::dyn_cast<clang::FunctionDecl>(names->getDecl()));
    if (ours != nullptr) {
      pointed_[ours->decl->getType().getCanonicalType().getAsString()].insert(
          ours);
    }
  }
}

AllPaths::AllPaths(const FuseProgram &program, const ErrorNames &errors)
    : program_(program), errors_(errors) {
  for (const auto &f : program.functions()) {
    AddPointed(f->stmts);
  }
  for (const VarDecl *var : program.variables()) {
    Statements parts;
    parts.TraverseStmt(const_cast<Expr *>(var->getInit()));
    AddPointed(parts.all);
  }
  for (const auto &[type, all] : pointed_) {
    if (all.size() > kFew &&
        absl::c_any_of(
            LedToBy(all, /*most=*/std::numeric_limits<size_t>::max()),
            [](const FuseFunction *absl_nonnull led) {
              return !RefusalsIn(*led).empty();
            })) {
      many_refuse_.insert(type);
    }
  }
}

const AllPaths::Functions *absl_nullable AllPaths::PointedBy(
    const Expr &called) const {
  auto it = pointed_.find(PointedType(called));
  return it == pointed_.end() ? nullptr : &it->second;
}

AllPaths::Functions AllPaths::LedToBy(const Functions &from,
                                      size_t most) const {
  Functions led;
  std::vector<const FuseFunction *> work(from.begin(), from.end());
  while (!work.empty()) {
    const FuseFunction *one = work.back();
    work.pop_back();
    if (!led.insert(one).second) {
      continue;
    }
    for (const Stmt *s : one->stmts) {
      if (const FuseFunction *ours = program_.Ours(CalleeOf(s))) {
        work.push_back(ours);
      }
      const Expr *called = CalledByPointer(s);
      const Functions *all = called == nullptr ? nullptr : PointedBy(*called);
      if (all != nullptr && all->size() <= most) {
        work.insert(work.end(), all->begin(), all->end());
      }
    }
  }
  return led;
}

Marks AllPaths::MayByMany(const Expr &called) const {
  std::string type = PointedType(called);
  if (!many_refuse_.contains(type)) {
    return {};
  }
  std::string field = NameOfLvalue(called.IgnoreParenImpCasts());
  return {{.kind = Mark::Kind::kByPointer,
           .of = field.empty() ? absl::StrCat("a pointer to ", type) : field}};
}

Marks AllPaths::MayByPointer(const Expr &called) const {
  const Functions *all = PointedBy(called);
  return all != nullptr && all->size() <= kFew ? LedTo(*all)
                                               : MayByMany(called);
}

Marks AllPaths::LedTo(const Functions &from) const {
  Marks may;
  for (const FuseFunction *led : LedToBy(from, kFew)) {
    AddAll(RefusalsIn(*led), may);
    for (const Stmt *s : led->stmts) {
      // What few lead to is there already.
      if (const Expr *called = CalledByPointer(s)) {
        AddAll(MayByMany(*called), may);
      }
    }
  }
  return may;
}

bool AllPaths::Refuses(const FuseFunction *absl_nonnull one,
                       std::string_view type) const {
  auto by_another = [&](const Stmt *absl_nonnull s) {
    const Expr *called = CalledByPointer(s);
    return called != nullptr && PointedType(*called) != type &&
           !MayByMany(*called).empty();
  };
  return absl::c_any_of(LedToBy({one}, kFew),
                        [&](const FuseFunction *absl_nonnull led) {
                          return !RefusalsIn(*led).empty() ||
                                 absl::c_any_of(led->stmts, by_another);
                        });
}

Refusers AllPaths::WhoRefusesBy(const std::string &type) const {
  Refusers by = {.is_by_pointer = true};
  for (const FuseFunction *one : pointed_.at(type)) {
    (Refuses(one, type) ? by.refuse : by.do_not).insert(one->where);
  }
  return by;
}

absl::btree_map<std::string, Refusers> AllPaths::WhoRefuses() const {
  constexpr bool kMay = true;
  absl::btree_map<std::string, Refusers> who;
  for (const auto &f : program_.functions()) {
    for (const Stmt *s : f->stmts) {
      if (std::optional<Mark::Kind> refuses = RefusalBy(s)) {
        std::string text = Mark{.kind = *refuses}.Text(kMay);
        std::string_view words = text;
        absl::ConsumePrefix(&words, "the connection");
        who[absl::StripLeadingAsciiWhitespace(words)].refuse.insert(f->where);
      }
      const Expr *called = CalledByPointer(s);
      for (const Mark &mark :
           called == nullptr ? Marks{} : MayByMany(*called)) {
        who.try_emplace(mark.Text(kMay), WhoRefusesBy(PointedType(*called)));
      }
    }
  }
  return who;
}

const Paths &AllPaths::Of(const FuseFunction &f) {
  // Those that wait, each for the one after it.
  std::vector<const FuseFunction *> work;
  auto begin = [&](const FuseFunction *absl_nullable one) {
    bool is_new = one != nullptr && made_.try_emplace(one).second;
    if (is_new) {
      work.push_back(one);
    }
    return is_new;
  };
  begin(&f);
  while (!work.empty()) {
    const FuseFunction *at = work.back();
    if (absl::c_none_of(at->stmts, [&](const Stmt *absl_nonnull s) {
          return begin(program_.Ours(CalleeOf(s)));
        })) {
      made_[at] = std::make_unique<Paths>(*at, errors_, *this);
      work.pop_back();
    }
  }
  return *made_.at(&f);
}

Outcome AllPaths::MarksWhere(const clang::FunctionDecl *absl_nullable callee,
                             absl::optional_ref<const Asked> asked) const {
  const FuseFunction *ours = program_.Ours(callee);
  auto it = made_.find(ours);
  if (it == made_.end()) {
    return {};
  }
  return it->second == nullptr ? Outcome{.may = LedTo({ours})}
                               : it->second->MarksWhere(asked);
}

std::optional<Paths::Run> Paths::RunAfter(const Stmt &branch,
                                          bool holds) const {
  for (const clang::CFGBlock *block : *cfg_) {
    if (block->getTerminatorStmt() != &branch) {
      continue;
    }
    const clang::CFGBlock *target =
        holds ? *block->succ_begin() : *block->succ_rbegin();
    if (target == nullptr) {
      return std::nullopt;
    }
    std::optional<State> state = StateAt(*target, branch);
    if (!state.has_value()) {
      return std::nullopt;
    }
    if (IsChoice(&branch)) {
      state->taken[&branch] = holds;
    }
    return RunFrom(*target, *std::move(state));
  }
  return std::nullopt;
}

std::optional<Outcome> Paths::After(const Stmt &branch, bool holds) const {
  std::optional<Run> run = RunAfter(branch, holds);
  return run.has_value() ? std::optional(OutcomeOf(run->ends)) : std::nullopt;
}

std::vector<const clang::CallExpr *> Paths::CallsAfter(const Stmt &branch,
                                                       bool holds) const {
  Run run = RunAfter(branch, holds).value_or(Run{});
  std::vector<const clang::CallExpr *> calls;
  // Clang builds a CFG from its end.
  for (const clang::CFGBlock *block : llvm::reverse(*cfg_)) {
    if (!run.in.contains(block)) {
      continue;
    }
    // No path goes on from the exit.
    bool is_again = absl::c_any_of(block->succs(), [&](const auto &next) {
      return Reaches(next, *block, /*past=*/cfg_->getExit());
    });
    for (const clang::CFGElement &element : *block) {
      if (const auto *call = llvm::dyn_cast<clang::CallExpr>(
              element.castAs<clang::CFGStmt>().getStmt())) {
        calls.insert(calls.end(), is_again ? 2 : 1, call);
      }
    }
  }
  return calls;
}

std::optional<Outcome> Paths::AfterEdge(const clang::CFGBlock &block,
                                        unsigned edge) const {
  auto in = whole_.in.find(&block);
  const clang::CFGBlock *next = NextOf(block, edge);
  if (in == whole_.in.end() || next == nullptr) {
    return std::nullopt;
  }
  std::vector<End> ends;
  return OutcomeFrom(*next,
                     Along(block, edge, Through(block, in->second, ends)));
}

std::vector<Paths::Way> Paths::AfterEach(
    const clang::SwitchStmt &choice) const {
  std::vector<Way> ways;
  for (const clang::CFGBlock *block : *cfg_) {
    if (block->getTerminatorStmt() != &choice) {
      continue;
    }
    for (unsigned edge = 0; edge < block->succ_size(); ++edge) {
      std::optional<Outcome> outcome = AfterEdge(*block, edge);
      if (!outcome.has_value()) {
        continue;
      }
      const clang::CFGBlock *next = NextOf(*block, edge);
      ways.push_back(
          {.of = llvm::dyn_cast_or_null<clang::CaseStmt>(next->getLabel()),
           .edge = edge,
           .outcome = *std::move(outcome)});
    }
  }
  return ways;
}

// Whether what goes to `to` from `block` does so only because it did not refuse
// there: it only refuses one way, and that way does not lead to `to`.
bool Paths::IsPast(const clang::CFGBlock &block,
                   const clang::CFGBlock &to) const {
  bool refuses = false;
  for (unsigned edge = 0; edge < block.succ_size(); ++edge) {
    std::optional<Outcome> outcome = AfterEdge(block, edge);
    if (!outcome.has_value() || !outcome->Refuses()) {
      continue;
    }
    if (ComesTo(block, edge, to)) {
      return false;
    }
    refuses = true;
  }
  return refuses;
}

std::vector<clang::CFGBlock *> Paths::Decide(
    clang::CFGBlock *absl_nonnull block) const {
  std::vector<clang::CFGBlock *> all;
  absl::flat_hash_set<clang::CFGBlock *> seen;
  std::vector<clang::CFGBlock *> work = {block};
  while (!work.empty()) {
    clang::CFGBlock *at = work.back();
    work.pop_back();
    for (clang::CFGBlock *decides : depends_.getControlDependencies(at)) {
      if (!seen.insert(decides).second) {
        continue;
      }
      work.push_back(decides);
      if (decides->getLastCondition() != nullptr) {
        all.push_back(decides);
      }
    }
  }
  return all;
}

std::vector<const Expr *> Paths::Deciding(const Stmt *absl_nonnull s) const {
  std::vector<const Expr *> conditions;
  if (auto at = blocks_.find(s); at != blocks_.end()) {
    for (const clang::CFGBlock *decides : Decide(at->second)) {
      if (!IsPast(*decides, *at->second)) {
        conditions.push_back(decides->getLastCondition());
      }
    }
  }
  return conditions;
}

std::vector<const Expr *> Paths::DecidingAll(const Stmt *absl_nonnull s) const {
  std::vector<const Expr *> conditions;
  if (auto at = blocks_.find(s); at != blocks_.end()) {
    for (const clang::CFGBlock *decides : Decide(at->second)) {
      conditions.push_back(decides->getLastCondition());
    }
  }
  return conditions;
}

std::vector<Paths::Side> Paths::Around(const Stmt *absl_nonnull branch,
                                       const Expr *absl_nonnull asks,
                                       bool past) const {
  Statements own;
  own.TraverseStmt(asks);
  std::vector<Side> sides;
  absl::flat_hash_set<clang::CFGBlock *> seen;
  std::vector<clang::CFGBlock *> work = {blocks_.at(branch)};
  while (!work.empty()) {
    clang::CFGBlock *block = work.back();
    work.pop_back();
    for (clang::CFGBlock *decides : depends_.getControlDependencies(block)) {
      const Expr *condition = decides->getLastCondition();
      if (condition == nullptr || !seen.insert(decides).second) {
        continue;
      }
      if (absl::c_linear_search(own.all, condition)) {
        work.push_back(decides);  // `X`, of `X && Y`
        continue;
      }
      std::optional<bool> holds = SideTo(*decides, *block);
      // One that a path goes round is not known there.
      if (holds.has_value() && !Reaches(&cfg_->getEntry(), *block, *decides) &&
          (past || !IsPast(*decides, *blocks_.at(branch)))) {
        sides.push_back({.condition = condition, .holds = *holds});
      }
    }
  }
  return sides;
}

}  // namespace dcfs
