// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/path_runner.h"

#include <climits>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "llvm/ADT/APInt.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/MathExtras.h"

namespace dcfs {
namespace {

using clang::CallExpr;
using clang::Expr;
using clang::FunctionDecl;
using clang::Stmt;
using clang::VarDecl;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

// A loop that counts further is run as one whose number is not known: no
// request has as many arguments.
constexpr int64_t kMostCounted = 8;
// The same of a pointer that goes through an array, in bytes from its base.
constexpr int64_t kMostPassed = 4096;

const Expr *absl_nullable ExprIn(const Stmt *absl_nullable s) {
  return llvm::dyn_cast_or_null<Expr>(s);
}

// The expressions whose values are of no more use once `e` has one.
std::vector<const Expr *> OperandsOf(const Expr *absl_nonnull e) {
  std::vector<const Expr *> operands;
  if (const auto *block = llvm::dyn_cast<clang::StmtExpr>(e)) {
    operands.push_back(LastOf(block));
  } else if (!llvm::isa<clang::InitListExpr>(e)) {
    absl::c_transform(e->children(), std::back_inserter(operands), ExprIn);
  }
  std::erase(operands, nullptr);
  return operands;
}

// Whether `block` ends with what goes its first way where its condition is not
// 0, and its second where it is.
bool GoesEitherWay(const clang::CFGBlock &block) {
  const Stmt *s = block.getTerminatorStmt();
  const auto *binary = llvm::dyn_cast_or_null<clang::BinaryOperator>(s);
  return ExprIn(block.getLastCondition()) != nullptr &&
         block.succ_size() == 2 &&
         ((binary != nullptr && binary->isLogicalOp()) ||
          llvm::isa<clang::IfStmt, clang::WhileStmt, clang::ForStmt,
                    clang::DoStmt, clang::ConditionalOperator>(s));
}

// The initialiser of what is `at` bytes into a variable that `e` is the one
// of, and what is left of `at`; null when that is no field of a struct.
const Expr *absl_nullable InitialiserAt(const Expr *absl_nullable e,
                                        int64_t at) {
  while (const auto *list = llvm::dyn_cast_or_null<clang::InitListExpr>(e)) {
    if (!list->getType()->isStructureType()) {
      return nullptr;
    }
    e = nullptr;
    unsigned index = 0;
    for (const clang::FieldDecl *field :
         list->getType()->getAsRecordDecl()->getDefinition()->fields()) {
      if (field->isUnnamedBitField()) {
        continue;
      }
      const Expr *init = list->getInit(index++);
      int64_t start = OffsetOf(field);
      if (start <= at &&
          at < start + SizeOf(field->getType(), field->getASTContext())) {
        e = init;
        at -= start;
        break;
      }
    }
  }
  return e;
}

// Where the variable that `e` names is, or what it stands for.
Val Name(State &s, const clang::DeclRefExpr *absl_nonnull e) {
  if (const auto *one = llvm::dyn_cast<clang::EnumConstantDecl>(e->getDecl())) {
    return Val::Int(one->getInitVal().getExtValue());
  }
  const auto *var = llvm::dyn_cast<VarDecl>(e->getDecl());
  return var != nullptr && var->hasLocalStorage()
             ? Val::At(s.LocalOf(var), 0)
             : Val{.kind = Kind::kStatic, .decl = e->getDecl()};
}

// Where the member of a struct that `e` is, is.
Val Member(const State &s, const clang::MemberExpr *absl_nonnull e) {
  Val v = s.Get(e->getBase());
  if (v.kind != Kind::kPointer && v.kind != Kind::kStatic) {
    return v.kind == Kind::kWithin ? v : Val{};
  }
  v.n += PlaceOf(FieldOf(e));
  return v;
}

// `n` and `by` times `size` more, as the kernel's numbers wrap.
int64_t Plus(int64_t n, int64_t by, int64_t size) {
  return static_cast<int64_t>(
      static_cast<uint64_t>(n) +
      (static_cast<uint64_t>(by) * static_cast<uint64_t>(size)));
}

// What `v` is as a value of `type`: a number has the bits that fit.
Val InType(const Val &v, clang::QualType type,
           const clang::ASTContext &context) {
  if (v.kind != Kind::kInt || !type->isIntegralOrEnumerationType()) {
    return v;
  }
  if (type->isBooleanType()) {
    return Val::Int(v.n != 0 ? 1 : 0);
  }
  bool is_unsigned = type->isUnsignedIntegerOrEnumerationType();
  unsigned width = context.getIntWidth(type);
  if (width >= llvm::APInt::APINT_BITS_PER_WORD) {
    // One that is too much for Val::n.
    return is_unsigned && v.n < 0 ? Val::NonZero() : v;
  }
  llvm::APInt bits =
      llvm::APInt(llvm::APInt::APINT_BITS_PER_WORD, static_cast<uint64_t>(v.n))
          .trunc(width);
  return Val::Int(is_unsigned ? static_cast<int64_t>(bits.getZExtValue())
                              : bits.getSExtValue());
}

// Puts the value of `e`, no list, in `to`.
void InitialiseOne(State &s, PathCell to, const Expr *absl_nonnull e,
                   const clang::ASTContext &context) {
  if (llvm::isa<clang::ImplicitValueInitExpr>(e)) {
    return;
  }
  Val v = s.Get(e);
  s.frames.back().values.erase(e->IgnoreParens());
  if (e->getType()->isRecordType() || e->getType()->isArrayType()) {
    s.bases.at(to.first).zeroed = false;
    return;
  }
  s.Put(to, SizeOf(e->getType(), context) * CHAR_BIT,
        v.kind == Kind::kAny ? s.New() : v);
}

// Whether `a == b`, or `a != b` where not `equal`; not known for some.
Val Compare(const State &s, const Val &a, const Val &b, bool equal) {
  if (a.kind == Kind::kInt && b.kind == Kind::kInt) {
    return Val::Int((a.n == b.n) == equal ? 1 : 0);
  }
  if (a.kind == Kind::kPointer && b.kind == Kind::kPointer &&
      a.base == b.base && a.n == b.n) {
    return Val::Int(equal ? 1 : 0);
  }
  if (a.IsZero() || b.IsZero()) {
    return s.TruthOf(a.IsZero() ? b : a, /*negate=*/equal);
  }
  return {};
}

// What `field` has once `v` is stored in it: a bit-field may have room for
// less.
Val Fitted(const Val &v, const clang::FieldDecl *absl_nonnull field) {
  if (!field->isBitField() || field->getType()->isBooleanType()) {
    return v;
  }
  // The top bit of a signed one is its sign.
  unsigned bits = field->getBitWidthValue() -
                  (field->getType()->isSignedIntegerType() ? 1 : 0);
  bool fits = v.kind == Kind::kTruth
                  ? bits > 0
                  : v.kind == Kind::kInt && v.n >= 0 &&
                        llvm::isUIntN(bits, static_cast<uint64_t>(v.n));
  return fits ? v : Val{};
}
// The same of what `lvalue` is.
Val Fitted(const Val &v, const Expr *absl_nonnull lvalue) {
  const clang::MemberExpr *member = MemberOf(lvalue);
  return member == nullptr ? v : Fitted(v, FieldOf(member));
}

// `v`, of `type`, which a loop may add to each time. One more than a number
// that is not known is not known: such a loop would have no end.
Val Settled(const Val &v, clang::QualType type) {
  bool known = type->isPointerType()
                   ? v.n <= kMostPassed
                   : v.kind == Kind::kInt && v.n <= kMostCounted;
  return known ? v : Val{};
}

// Whether `e` adds or takes numbers, or a number of bytes of a pointer.
bool IsOfOnes(const clang::BinaryOperator *absl_nonnull e,
              const clang::ASTContext &context) {
  clang::QualType left = e->getLHS()->getType();
  bool adds = e->isAdditiveOp() || e->getOpcode() == clang::BO_AddAssign ||
              e->getOpcode() == clang::BO_SubAssign;
  return adds && (!left->isPointerType() ||
                  SizeOf(left->getPointeeType(), context) == 1);
}

// Whether something can be added to `v`.
bool HasNumber(const Val &v) {
  return v.kind == Kind::kInt || v.kind == Kind::kPointer;
}

// Whether `left < right`, or what other order `e` asks for.
Val Order(const State &s, const clang::BinaryOperator *absl_nonnull e,
          const Val &left, const Val &right) {
  if (left.kind == Kind::kInt && right.kind == Kind::kInt) {
    std::strong_ordering order = left.n <=> right.n;
    bool or_equal =
        e->getOpcode() == clang::BO_LE || e->getOpcode() == clang::BO_GE;
    bool less =
        e->getOpcode() == clang::BO_LT || e->getOpcode() == clang::BO_LE;
    bool so = (or_equal && order == 0) || (less ? order < 0 : order > 0);
    return Val::Int(so ? 1 : 0);
  }
  // Of what is never below 0.
  if (!e->getLHS()->getType()->isUnsignedIntegerType()) {
    return {};
  }
  if (e->getOpcode() == clang::BO_GT && right.IsZero()) {
    return s.TruthOf(left, /*negate=*/false);
  }
  return e->getOpcode() == clang::BO_LT && left.IsZero()
             ? s.TruthOf(right, /*negate=*/false)
             : Val{};
}

// Forgets the variables of the function that runs whose value is of no more
// use: `live` are the others.
void Forget(State &s, const absl::flat_hash_set<const VarDecl *> &live) {
  absl::erase_if(s.frames.back().locals, [&](const auto &local) {
    return local.first->getType()->isScalarType() &&
           !live.contains(local.first);
  });
}

// Starts `f`, which is given `arguments`.
void Enter(State &s, const FunctionDecl *absl_nonnull f,
           const std::vector<Val> &arguments) {
  s.frames.emplace_back();
  for (size_t i = 0; i < f->getNumParams(); ++i) {
    const VarDecl *parameter = f->getParamDecl(static_cast<unsigned>(i));
    int base = s.LocalOf(parameter);
    if (!parameter->getType()->isRecordType()) {
      s.Put({base, 0},
            SizeOf(parameter->getType(), f->getASTContext()) * CHAR_BIT,
            arguments[i].kind == Kind::kAny ? s.New() : arguments[i]);
    }
  }
}

// Ends the function that runs, and gives what it returns.
Val Return(State &s) {
  Val returned = s.frames.back().returned;
  absl::flat_hash_set<int> gone;
  for (const auto &[var, base] : s.frames.back().locals) {
    gone.insert(base);
  }
  s.frames.pop_back();
  s.EraseCells(
      [&](const auto &cell) { return gone.contains(cell.first.first); });
  for (auto &[cell, v] : s.cells) {
    if (gone.contains(v.base)) {
      v = Val::NonZero();
    }
  }
  return gone.contains(returned.base) ? Val{} : returned;
}

// Where the switch that ends `block` goes with `n`; null when a case of it is
// no one number.
const clang::CFGBlock *absl_nullable CaseOf(const clang::CFGBlock &block,
                                            int64_t n,
                                            const clang::ASTContext &context) {
  const clang::CFGBlock *other = nullptr;
  for (const clang::CFGBlock::AdjacentBlock &next : block.succs()) {
    const clang::CFGBlock *to = next.getReachableBlock();
    if (to == nullptr) {
      continue;
    }
    const auto *one = llvm::dyn_cast_or_null<clang::CaseStmt>(to->getLabel());
    if (one == nullptr) {
      other = to;
      continue;
    }
    // Labels in a row are blocks of their own.
    std::optional<int64_t> value = ConstantOf(one->getLHS(), context);
    if (one->getRHS() != nullptr || !value.has_value()) {
      return nullptr;
    }
    if (value == n) {
      return to;
    }
  }
  return other;
}

// Where `s` goes from the end of `block`.
std::vector<std::pair<State, const clang::CFGBlock *>> Leave(
    State s, const clang::CFGBlock &block, const clang::ASTContext &context,
    absl::FunctionRef<void(State &, const Val &, bool)> learned) {
  std::vector<std::pair<State, const clang::CFGBlock *>> to;
  Val v;
  if (const Expr *condition = ExprIn(block.getLastCondition())) {
    v = s.Get(condition);
    // `x ?: y` uses it after that.
    if (!llvm::isa_and_nonnull<clang::BinaryConditionalOperator>(
            block.getTerminatorStmt())) {
      s.frames.back().values.erase(condition->IgnoreParens());
    }
  }
  if (llvm::isa_and_nonnull<clang::SwitchStmt>(block.getTerminatorStmt()) &&
      v.kind == Kind::kInt) {
    if (const clang::CFGBlock *next = CaseOf(block, v.n, context)) {
      to.emplace_back(std::move(s), next);
      return to;
    }
  }
  bool either = GoesEitherWay(block);
  bool first = true;
  for (const clang::CFGBlock::AdjacentBlock &next : block.succs()) {
    State taken = s;
    if (next.getReachableBlock() != nullptr &&
        (!either || taken.Learn(v, first))) {
      if (either) {
        learned(taken, v, first);
      }
      to.emplace_back(std::move(taken), next.getReachableBlock());
    }
    first = false;
  }
  return to;
}

// Where the paths through a function come by, each a block and a state there.
class Rounds {
 public:
  // A path comes to `where` from `from`; whether it is the first there.
  std::pair<int, bool> Come(int from, const std::string &where) {
    auto [it, is_new] =
        numbers_.try_emplace(where, static_cast<int>(from_.size()));
    if (is_new) {
      from_.emplace_back();
    }
    if (from >= 0) {
      from_.at(static_cast<size_t>(it->second)).push_back(from);
    }
    return {it->second, is_new};
  }
  // A path ends at `at`.
  void End(int at) { ends_.push_back(at); }
  // Whether some path goes on to an end from each place.
  bool AllEnd() const {
    absl::flat_hash_set<int> good(ends_.begin(), ends_.end());
    std::vector<int> work = ends_;
    while (!work.empty()) {
      int at = work.back();
      work.pop_back();
      for (int from : from_.at(static_cast<size_t>(at))) {
        if (good.insert(from).second) {
          work.push_back(from);
        }
      }
    }
    return good.size() == from_.size();
  }

 private:
  absl::flat_hash_map<std::string, int> numbers_;
  std::vector<std::vector<int>> from_;  // where paths come to each from
  std::vector<int> ends_;
};

}  // namespace

// What `address`, in a variable at file scope, has.
PathValue LoadStatic(const Val &address) {
  const auto *var = llvm::dyn_cast<VarDecl>(address.decl);
  const VarDecl *defined =
      var == nullptr ? nullptr : var->getInitializingDeclaration();
  if (defined == nullptr || !var->getType().isConstQualified()) {
    return {};
  }
  const Expr *e = InitialiserAt(defined->getInit(), address.n);
  if (e == nullptr) {
    return {};
  }
  const Expr *value = e->IgnoreParenCasts();
  if (const Expr *to = AddressedBy(value)) {
    value = to->IgnoreParenCasts();
  }
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(value);
  return ref != nullptr && llvm::isa<FunctionDecl>(ref->getDecl())
             ? Val{.kind = Kind::kStatic, .decl = ref->getDecl()}
             : Val{};
}

PathRunner::~PathRunner() = default;

// The functions below call one another: a function is run where another calls
// it. None is run in itself (Run), so they go as deep as fs/fuse's calls do.
// NOLINTBEGIN(misc-no-recursion): the comment above.

// --- Expressions.

Val PathRunner::Unary(State &s, const clang::UnaryOperator *absl_nonnull e) {
  Val v = s.Get(e->getSubExpr());
  switch (e->getOpcode()) {
    case clang::UO_AddrOf:
    case clang::UO_Deref:
    case clang::UO_Extension:
    case clang::UO_Plus:
      return v;
    case clang::UO_LNot:
      return s.TruthOf(v, /*negate=*/true);
    case clang::UO_Minus:
      return v.kind == Kind::kInt ? Val::Int(Plus(0, -1, v.n)) : Val{};
    default:
      return e->isIncrementDecrementOp() ? Step(s, e, v) : Val{};
  }
}

// `x++` and the like, of what is at `address`.
Val PathRunner::Step(State &s, const clang::UnaryOperator *absl_nonnull e,
                     const Val &address) {
  Val before;
  Val after;
  if (counts_) {
    before = Load(s, address, e->getSubExpr());
    bool up = e->isIncrementOp();
    after = Settled(InType(Sum(before, Val::Int(up ? 1 : -1), e->getType()),
                           e->getType(), Context()),
                    e->getType());
    if (after.kind == Kind::kAny) {
      after = Added(s, up ? clang::BO_Add : clang::BO_Sub, before, Val::Int(1))
                  .value_or(Val{});
    }
    after = Fitted(after, e->getSubExpr());
  }
  Store(s, address, after, e->getSubExpr());
  return e->isPrefix() ? after : before;
}

// `left` and `right` more, of `type`: a number, or a pointer to so many things.
Val PathRunner::Sum(Val left, const Val &right, clang::QualType type) const {
  if (right.kind != Kind::kInt || !HasNumber(left)) {
    return {};
  }
  left.n = Plus(
      left.n, right.n,
      type->isPointerType() ? SizeOf(type->getPointeeType(), Context()) : 1);
  return left;
}

Val PathRunner::Assign(State &s, const clang::BinaryOperator *absl_nonnull e) {
  Val v = s.Get(e->getRHS());
  if (v.kind == Kind::kAny) {
    v = s.New();
  }
  Assigning(s, e, v);
  v = Fitted(v, e->getLHS());
  Store(s, s.Get(e->getLHS()), v, e->getLHS());
  return v;
}

// `x |= y` and the like, of what is at `address`.
Val PathRunner::AssignMore(State &s,
                           const clang::BinaryOperator *absl_nonnull e,
                           const Val &address, const Val &more) {
  Val after;
  if (counts_) {
    Val before = Load(s, address, e->getLHS());
    clang::BinaryOperatorKind op =
        clang::BinaryOperator::getOpForCompoundAssignment(e->getOpcode());
    if (op == clang::BO_Or && before.kind == Kind::kInt &&
        more.kind == Kind::kInt) {
      after = Val::Int(before.n | more.n);
    } else if (IsOfOnes(e, Context())) {
      Val by = more;
      by.n = Plus(0, more.n, op == clang::BO_Add ? 1 : -1);
      after =
          Added(s, op, before, more)
              .value_or(Settled(Sum(before, by, e->getType()), e->getType()));
    }
    after = Changed(s, e, after, before, more);
    after = Fitted(InType(after, e->getType(), Context()), e->getLHS());
  }
  Store(s, address, after, e->getLHS());
  return after;
}

// The pointer `left` and so many things more, or less.
Val PathRunner::Past(const clang::BinaryOperator *absl_nonnull e, Val left,
                     const Val &right) const {
  std::optional<int64_t> by = NumberOf(right, e->getRHS());
  if (!by.has_value()) {
    return {.kind = Kind::kWithin, .base = left.base};
  }
  int64_t size = SizeOf(e->getLHS()->getType()->getPointeeType(), Context());
  left.n = Plus(left.n, *by, e->getOpcode() == clang::BO_Add ? size : -size);
  return left;
}

// `left + right`, or less; nothing where neither is followed.
std::optional<Val> PathRunner::Additive(
    State &s, const clang::BinaryOperator *absl_nonnull e, const Val &left,
    const Val &right) {
  if (IsOfOnes(e, Context())) {
    if (std::optional<Val> sum = Added(s, e->getOpcode(), left, right)) {
      return sum;
    }
  }
  if (left.kind == Kind::kPointer && e->getLHS()->getType()->isPointerType()) {
    return Past(e, left, right);
  }
  if (!counts_ || right.kind != Kind::kInt) {
    return std::nullopt;
  }
  Val by = Val::Int(Plus(0, right.n, e->getOpcode() == clang::BO_Add ? 1 : -1));
  return Sum(left, by, e->getType());
}

Val PathRunner::Binary(State &s, const clang::BinaryOperator *absl_nonnull e) {
  if (e->getOpcode() == clang::BO_Assign) {
    return Assign(s, e);
  }
  Val left = s.Get(e->getLHS());
  Val right = s.Get(e->getRHS());
  if (e->isCompoundAssignmentOp()) {
    return AssignMore(s, e, left, right);
  }
  if (e->getOpcode() == clang::BO_Comma) {
    return right;
  }
  if (e->isLogicalOp()) {
    return Logical(s, e, right);
  }
  return Computed(s, e, Operation(s, e, left, right), left, right);
}

// `a || b` or `a && b`, whose `b` came to `right`, or was not run.
Val PathRunner::Logical(const State &s,
                        const clang::BinaryOperator *absl_nonnull e,
                        const Val &right) {
  const auto *more =
      llvm::dyn_cast<clang::BinaryOperator>(e->getRHS()->IgnoreParens());
  if (more != nullptr && more->isLogicalOp()) {
    return {};  // the CFG leaves `b || c` from its `b`, with no value for it
  }
  if (right.kind == Kind::kAny) {
    return Val::Int(e->getOpcode() == clang::BO_LOr ? 1 : 0);
  }
  return s.TruthOf(right, /*negate=*/false);
}

// The same of one that stores nothing.
Val PathRunner::Operation(State &s, const clang::BinaryOperator *absl_nonnull e,
                          const Val &left, const Val &right) {
  if (e->isEqualityOp()) {
    return Compare(s, left, right, e->getOpcode() == clang::BO_EQ);
  }
  if (e->isAdditiveOp()) {
    if (std::optional<Val> sum = Additive(s, e, left, right)) {
      return *sum;
    }
  }
  if (counts_ && e->isRelationalOp()) {
    return Ordered(s, e, left, right).value_or(Order(s, e, left, right));
  }
  if (counts_ && e->getOpcode() == clang::BO_And && left.kind == Kind::kInt &&
      right.kind == Kind::kInt) {
    return Val::Int(left.n & right.n);
  }
  if (std::optional<int64_t> n = ConstantOf(e, Context())) {
    return Val::Int(*n);
  }
  Escape(left);
  Escape(right);
  return {};
}

// The number that `e`, whose value is `v`, is; nothing when it is not known.
std::optional<int64_t> PathRunner::NumberOf(const Val &v,
                                            const Expr *absl_nonnull e) const {
  return counts_ && v.kind == Kind::kInt ? v.n : ConstantOf(e, Context());
}

Val PathRunner::Cast(State &s, const clang::CastExpr *absl_nonnull e) {
  const Expr *from = e->getSubExpr();
  Val v = s.Get(from);
  switch (e->getCastKind()) {
    case clang::CK_LValueToRValue:
      return Load(s, v, from);
    case clang::CK_NullToPointer:
      return Val::Int(0);
    case clang::CK_IntegralToBoolean:
    case clang::CK_PointerToBoolean:
      return s.TruthOf(v, /*negate=*/false);
    case clang::CK_IntegralCast: {
      int64_t to_size = SizeOf(e->getType(), Context());
      int64_t from_size = SizeOf(from->getType(), Context());
      // A narrower one may be 0 where it was not, and a sum may have wrapped.
      bool fits =
          v.kind == Kind::kNonZero &&
          (to_size > from_size || (v.n > 0 && v.n <= to_size * CHAR_BIT));
      return v.kind == Kind::kInt || to_size == from_size || fits ||
                     (to_size > from_size && v.n == 0)
                 ? v
                 : Narrowed(s, v, *from);
    }
    case clang::CK_BitCast:
    case clang::CK_NoOp:
    case clang::CK_PointerToIntegral:
    case clang::CK_IntegralToPointer:
    case clang::CK_ArrayToPointerDecay:
    case clang::CK_FunctionToPointerDecay:
      return v;
    default:
      Escape(v);
      return {};
  }
}

Val PathRunner::Element(State &s,
                        const clang::ArraySubscriptExpr *absl_nonnull e) {
  Val v = s.Get(e->getBase());
  std::optional<int64_t> index = NumberOf(s.Get(e->getIdx()), e->getIdx());
  if (v.kind == Kind::kPointer && index.has_value()) {
    v.n = Plus(v.n, *index, SizeOf(e->getType(), Context()));
    return v;
  }
  Escape(v);
  return v.base >= 0 ? Val{.kind = Kind::kWithin, .base = v.base} : Val{};
}

// Of a kind that has no rule: its operands go where they are not followed.
Val PathRunner::EvaluateOther(State &s, const Expr *absl_nonnull e) {
  if (std::optional<int64_t> n = ConstantOf(e, Context())) {
    return Val::Int(*n);
  }
  for (const Stmt *child : e->children()) {
    if (const Expr *operand = ExprIn(child)) {
      Escape(s.Get(operand));
    }
  }
  return {};
}

Val PathRunner::Evaluate(State &s, const Expr *absl_nonnull e) {
  Val v = EvaluateOne(s, e);
  return e->isPRValue() ? InType(v, e->getType(), Context()) : v;
}

Val PathRunner::EvaluateOne(State &s, const Expr *absl_nonnull e) {
  if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(e)) {
    return Name(s, ref);
  }
  if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(e)) {
    return Member(s, member);
  }
  if (const auto *element = llvm::dyn_cast<clang::ArraySubscriptExpr>(e)) {
    return Element(s, element);
  }
  if (const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(e)) {
    return Unary(s, unary);
  }
  if (const auto *binary = llvm::dyn_cast<clang::BinaryOperator>(e)) {
    return Binary(s, binary);
  }
  if (const auto *cast = llvm::dyn_cast<clang::CastExpr>(e)) {
    return Cast(s, cast);
  }
  if (const auto *either = llvm::dyn_cast<clang::ConditionalOperator>(e)) {
    Val v = s.Get(either->getTrueExpr());
    return v.kind == Kind::kAny ? s.Get(either->getFalseExpr()) : v;
  }
  if (const auto *block = llvm::dyn_cast<clang::StmtExpr>(e)) {
    const Expr *last = LastOf(block);
    return last == nullptr ? Val{} : s.Get(last);
  }
  if (llvm::isa<clang::InitListExpr>(e)) {
    return {};  // Initialise takes it
  }
  return EvaluateOther(s, e);
}

void PathRunner::InitialiseField(State &s, PathCell record,
                                 const clang::FieldDecl *absl_nonnull field,
                                 const Expr *absl_nonnull e) {
  PathCell to = {record.first, record.second + PlaceOf(field)};
  Initialise(s, to, e);
  // Of a struct the first field, which is at the same place, had its turn.
  if (auto it = s.cells.find(to);
      it != s.cells.end() && !field->getType()->isRecordType()) {
    s.widths[to] = WidthOf(field);
    if (Val v = Fitted(it->second, field); v.kind == Kind::kAny) {
      it->second = s.New();
    }
    Initialised(s, to, it->second, NameOfField(field));
  }
}

void PathRunner::Initialise(State &s, PathCell to, const Expr *absl_nonnull e) {
  const auto *list = llvm::dyn_cast<clang::InitListExpr>(e->IgnoreParens());
  if (list == nullptr) {
    InitialiseOne(s, to, e, Context());
    return;
  }
  if (list->getType()->isScalarType()) {
    InitialiseOne(s, to, list->getInit(0), Context());
    return;
  }
  if (const clang::FieldDecl *field = list->getInitializedFieldInUnion()) {
    InitialiseField(s, to, field, list->getInit(0));
    return;
  }
  if (const auto *record = list->getType()->getAsRecordDecl()) {
    unsigned index = 0;
    for (const clang::FieldDecl *field : record->getDefinition()->fields()) {
      if (!field->isUnnamedBitField() && index < list->getNumInits()) {
        InitialiseField(s, to, field, list->getInit(index++));
      }
    }
    return;
  }
  for (const Expr *element : list->inits()) {
    Initialise(s, to, element);
    to.second += SizeOf(element->getType(), Context());
  }
}

void PathRunner::Declare(State &s, const VarDecl *absl_nonnull var) {
  // A new one each time (C11 6.2.4p6).
  s.frames.back().locals.erase(var);
  int base = s.LocalOf(var);
  if (var->hasInit()) {
    s.bases.at(base).zeroed = !var->getType()->isScalarType();
    Initialise(s, {base, 0}, var->getInit());
  }
}

// --- Functions.

std::vector<State> PathRunner::StepExpression(State s,
                                              const Expr *absl_nonnull e,
                                              const PathBody &body) {
  Outcomes outcomes;
  if (const auto *call = llvm::dyn_cast<CallExpr>(e)) {
    outcomes = Call(std::move(s), call);
  } else {
    Val v = Evaluate(s, e);
    outcomes.push_back({.state = std::move(s), .returned = v});
  }
  std::vector<State> after;
  for (Outcome &one : outcomes) {
    auto &values = one.state.frames.back().values;
    for (const Expr *operand : OperandsOf(e)) {
      values.erase(operand->IgnoreParens());
    }
    values.erase(e);
    // An arm that has no value is told from the one that was not taken.
    if (body.arms.contains(e) && one.returned.kind == Kind::kAny) {
      one.returned = one.state.New();
    }
    if (body.used.contains(e) && one.returned.kind != Kind::kAny) {
      values[e] = one.returned;
    }
    after.push_back(std::move(one.state));
  }
  return after;
}

void PathRunner::StepAssembly(State &s,
                              const clang::AsmStmt *absl_nonnull assembly) {
  std::vector<Val> given;
  for (const Stmt *child : assembly->children()) {
    if (const Expr *operand = ExprIn(child)) {
      given.push_back(s.Get(operand));
      s.frames.back().values.erase(operand->IgnoreParens());
    }
  }
  AssemblyOf(s, *assembly, given);
}

// Runs one element of a block.
std::vector<State> PathRunner::StepOne(State s, const Stmt *absl_nonnull stmt,
                                       const PathBody &body) {
  if (const Expr *e = ExprIn(stmt); e != nullptr && e == e->IgnoreParens()) {
    return StepExpression(std::move(s), e, body);
  }
  if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(stmt)) {
    for (const clang::Decl *d : decls->decls()) {
      if (const auto *var = llvm::dyn_cast<VarDecl>(d)) {
        Declare(s, var);
      }
    }
  } else if (const auto *returns = llvm::dyn_cast<clang::ReturnStmt>(stmt)) {
    if (const Expr *value = returns->getRetValue()) {
      s.frames.back().returned = s.Get(value);
      s.frames.back().values.clear();
    }
  } else if (const auto *assembly = llvm::dyn_cast<clang::AsmStmt>(stmt)) {
    StepAssembly(s, assembly);
  }
  std::vector<State> after;
  after.push_back(std::move(s));
  return after;
}

// The states that `s` may be at the end of `block`.
std::vector<State> PathRunner::RunBlock(State s, const clang::CFGBlock &block,
                                        const PathBody &body) {
  std::vector<State> states;
  states.push_back(std::move(s));
  for (const clang::CFGElement &element : block) {
    std::vector<State> after;
    for (State &one : states) {
      if (++steps_ > max_steps_) {
        Refuse("it has too many paths");
        return {};
      }
      if (auto stmt = element.getAs<clang::CFGStmt>()) {
        absl::c_move(StepOne(std::move(one), stmt->getStmt(), body),
                     std::back_inserter(after));
        continue;
      }
      if (auto cleanup = element.getAs<clang::CFGCleanupFunction>()) {
        Cleanup(one, *cleanup->getVarDecl());
      }
      after.push_back(std::move(one));
    }
    states = std::move(after);
  }
  return states;
}

// The blocks that `s` goes on to from `block`, and what it is there; none where
// the path ends there, or what it learned cannot be.
std::vector<std::pair<State, const clang::CFGBlock *>> PathRunner::After(
    State s, const clang::CFGBlock &block, const PathBody &body) {
  std::vector<std::pair<State, const clang::CFGBlock *>> next;
  std::vector<State> after = RunBlock(std::move(s), block, body);
  if (block.hasNoReturnElement()) {
    return next;  // the CFG goes on to the exit, and the path does not
  }
  auto learned = [&](State &taken, const Val &v, bool nonzero) {
    Learned(taken, v, nonzero);
  };
  for (State &one : after) {
    absl::c_move(Leave(std::move(one), block, Context(), learned),
                 std::back_inserter(next));
  }
  return next;
}

PathRunner::Outcomes PathRunner::Run(const FunctionDecl *absl_nonnull f,
                                     const std::vector<Val> &arguments,
                                     State s) {
  std::unique_ptr<PathBody> &body = bodies_[f];
  if (body == nullptr) {
    body = PathBodyOf(f);
  }
  const PathBody &code = *body;
  if (absl::c_linear_search(running_, f) || code.cfg == nullptr) {
    Refuse(absl::StrCat("it calls ", WhereOf(f),
                        ", which calls it, or of which Clang builds no CFG"));
    return {};
  }
  running_.push_back(f);
  Enter(s, f, arguments);
  Outcomes outcomes;
  Rounds rounds;
  absl::flat_hash_map<const clang::CFGBlock *, int> times;
  // With where each comes from, of `rounds`.
  std::vector<std::tuple<State, const clang::CFGBlock *, int>> work;
  work.emplace_back(std::move(s), &code.cfg->getEntry(), -1);
  while (!work.empty() && !Refused()) {
    auto [state, block, from] = std::move(work.back());
    work.pop_back();
    Forget(state, code.live.at(block));
    int &before = times[block];
    before += static_cast<int>(code.in_loops.contains(block));
    Arrived(state, before);
    state.Rename();
    auto [at, is_new] =
        rounds.Come(from, absl::StrCat(block->getBlockID(), " ", state.Key()));
    if (!is_new) {
      continue;
    }
    if (block == &code.cfg->getExit()) {
      Val returned = Return(state);
      outcomes.push_back({.state = std::move(state), .returned = returned});
      rounds.End(at);
      continue;
    }
    auto after = After(std::move(state), *block, code);
    if (after.empty()) {
      rounds.End(at);
    }
    for (auto &[taken, next] : after) {
      work.emplace_back(std::move(taken), next, at);
    }
  }
  if (!Refused() && !rounds.AllEnd()) {
    Refuse("it has a loop that no path leaves");
  }
  running_.pop_back();
  return outcomes;
}

// NOLINTEND(misc-no-recursion)

}  // namespace dcfs
