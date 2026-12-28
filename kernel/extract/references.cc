// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/references.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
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
#include "absl/functional/function_ref.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/counted_code.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::CallExpr;
using clang::Expr;
using clang::FunctionDecl;
using clang::Stmt;
using clang::VarDecl;
using State = PathState;
using Base = PathBase;
using Val = PathValue;
using Kind = PathValue::Kind;

// More references than this are not told apart: one that is forgotten is never
// dropped.
constexpr int kMaxTaken = 3;
// No pointer is longer: a store of fewer bytes changes the one it is in.
constexpr int64_t kPointerSize = 8;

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

// What `address`, in a variable at file scope, has.
Val LoadStatic(const Val &address) {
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

// Changes what `s` has of one object that a path has no more of.
void End(Base &object) {
  object.first = 0;
  object.taken = 0;
  object.ended = true;
}

// Whether the object of a file's was dropped on the path that ends in `s`.
bool IsClosed(const State &s) {
  return s.closed || absl::c_any_of(s.bases, [](const auto &b) {
           return b.second.in_file && b.second.dropped;
         });
}

bool HasReference(const State &s) {
  return absl::c_any_of(s.bases, [](const auto &b) {
    return b.second.first + b.second.taken > 0;
  });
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
  v.n += OffsetOf(FieldOf(e));
  return v;
}

// Puts the value of `e`, no list, in `to`.
void InitialiseOne(State &s, PathCell to, const Expr *absl_nonnull e) {
  if (llvm::isa<clang::ImplicitValueInitExpr>(e)) {
    return;
  }
  Val v = s.Get(e);
  s.frames.back().values.erase(e->IgnoreParens());
  if (e->getType()->isRecordType() || e->getType()->isArrayType()) {
    s.bases.at(to.first).zeroed = false;
    return;
  }
  s.cells[to] = v.kind == Kind::kAny ? s.New() : v;
}

// Whether `a == b`, or `a != b` where not `equal`; not known for some.
Val Compare(const State &s, const Val &a, const Val &b, bool equal) {
  if (a.kind == Kind::kInt && b.kind == Kind::kInt) {
    return Val::Int((a.n == b.n) == equal ? 1 : 0);
  }
  if (a.IsZero() || b.IsZero()) {
    return s.TruthOf(a.IsZero() ? b : a, /*negate=*/equal);
  }
  return {};
}

// Whether `v` leads to memory.
bool HasBase(const Val &v) {
  return v.kind == Kind::kPointer || v.kind == Kind::kWithin;
}

// Whether `field`, at `cell`, may hold a reference that who frees the memory
// may drop: one that was not yet dropped, in memory that others have.
bool MayHoldAt(const State &s, PathCell cell, std::string_view field) {
  return !field.empty() && !s.IsLocal(cell.first) &&
         absl::c_none_of(s.unfreed,
                         [&](const PathDebt &d) { return d.cell == cell; });
}

class Follower {
 public:
  Follower(CountedCode code, int max_steps)
      : code_(std::move(code)), max_steps_(max_steps) {}
  References Follow();

 private:
  // What a function does when nothing is known of what it is given.
  struct Status {
    bool alone = false;  // each reference it drops, it took itself
    bool gave = false;   // it leaves one with its caller
    absl::btree_set<std::string> refused = {};
  };
  // The end of a path through an expression or a function.
  struct Outcome {
    State state;
    Val returned = {};
  };
  using Outcomes = std::vector<Outcome>;
  // Says what is known of what a function is given.
  using Known = absl::FunctionRef<void(State &, const std::vector<Val> &)>;

  const clang::ASTContext &Context() const {
    return running_.back()->getASTContext();
  }
  void Refuse(std::string_view why) {
    refusals_->insert(absl::StrCat(code_.WhereOf(running_.back()), ": ", why));
  }

  const Status &StatusOf(const FunctionDecl *absl_nonnull f);
  Status Alone(const FunctionDecl *absl_nonnull f, Known known);
  // Whether `f` may only be called by who is followed.
  bool IsHeld(const FunctionDecl *absl_nullable f);
  bool IsHeld(const Val &v);
  bool IsCarried(const State &s, const Val &v);
  bool Carries(const State &s, const Val &v);
  void Escape(const Val &v);

  Outcomes Run(const FunctionDecl *absl_nonnull f,
               const std::vector<Val> &arguments, State s);
  std::vector<State> RunBlock(State s, const clang::CFGBlock &block,
                              const PathBody &body);
  std::vector<State> Step(State s, const Stmt *absl_nonnull stmt,
                          const PathBody &body);
  std::vector<State> StepExpression(State s, const Expr *absl_nonnull e,
                                    const PathBody &body);
  void StepAssembly(State &s, const clang::AsmStmt *absl_nonnull assembly);

  Val Evaluate(State &s, const Expr *absl_nonnull e);
  Val EvaluateOther(State &s, const Expr *absl_nonnull e);

  Val Element(State &s, const clang::ArraySubscriptExpr *absl_nonnull e);
  Val Unary(State &s, const clang::UnaryOperator *absl_nonnull e);
  Val Binary(State &s, const clang::BinaryOperator *absl_nonnull e);
  Val Assign(State &s, const clang::BinaryOperator *absl_nonnull e);
  Val Cast(State &s, const clang::CastExpr *absl_nonnull e);
  void Declare(State &s, const VarDecl *absl_nonnull var);
  void Initialise(State &s, PathCell to, const Expr *absl_nonnull e);
  void InitialiseField(State &s, PathCell record,
                       const clang::FieldDecl *absl_nonnull field,
                       const Expr *absl_nonnull e);

  Val Load(State &s, const Val &address, const Expr *absl_nonnull lvalue);
  void LoadRecord(const State &s, const Val &address,
                  const Expr *absl_nonnull lvalue);
  void LoadSent(State &s, PathCell cell,
                const clang::FieldDecl *absl_nonnull field, Base &loaded);
  // Stores `v`, of `type`, at `address`, `name` of a struct or empty.
  void Store(State &s, const Val &address, Val v, clang::QualType type,
             const std::string &name);
  void StoreInMemory(State &s, const Val &address, const Val &v,
                     const std::string &name);
  void StoreInFile(State &s, const Val &v);
  void StoreSent(State &s, int object, const Val &v);
  void Hold(State &s, PathCell cell, const Val &v, const std::string &name);
  void Change(State &s, int sent, bool fills);
  void Settle(State &s);

  Outcomes Call(State s, const CallExpr *absl_nonnull e);
  std::optional<Outcomes> CallKnown(State &s, std::string_view name,
                                    const CallExpr *absl_nonnull e,
                                    const std::vector<Val> &arguments);
  Outcomes CallCount(State s, std::string_view name, Val object,
                     const clang::MemberExpr *absl_nonnull count,
                     const CallExpr *absl_nonnull e);
  Outcomes FinishOpen(State s, const std::vector<Val> &arguments);
  Outcomes Drop(State s, int object);
  Val CallOther(State &s, const std::vector<Val> &arguments);
  void Free(State &s, const Val &v);

  void CheckFiles();
  void CheckFile(const VarDecl *absl_nonnull operations);
  void Report();
  absl::flat_hash_set<const FunctionDecl *> LedTo();
  void RefuseAs(const Status &status) {
    refused_.insert(status.refused.begin(), status.refused.end());
  }

  CountedCode code_;
  absl::btree_set<std::string> demanded_;  // the holders that were found
  absl::flat_hash_map<const FunctionDecl *, std::unique_ptr<Status>> statuses_;
  absl::flat_hash_map<const FunctionDecl *, std::unique_ptr<PathBody>> bodies_;
  absl::flat_hash_set<const FunctionDecl *> escaped_;
  absl::btree_set<std::string> refused_;

  // Of the function whose Status is found, and those it calls.
  std::vector<const FunctionDecl *> running_;
  absl::btree_set<std::string> *absl_nullable refusals_ = nullptr;
  int steps_ = 0;
  int max_steps_;
};

// The functions below call one another: a function is run where another calls
// it. None is run in itself (Run), so they go as deep as fs/fuse's calls do.
// NOLINTBEGIN(misc-no-recursion): the comment above.

// --- Who must be followed.

bool Follower::IsHeld(const FunctionDecl *absl_nullable f) {
  const FunctionDecl *known = f;
  return code_.IsRelevant(known) && !StatusOf(known).alone;
}

// Whether `v` is a function that must not be called by who is not followed, or
// a table with one.
bool Follower::IsHeld(const Val &v) {
  if (v.kind != Kind::kStatic) {
    return false;
  }
  if (const auto *f = llvm::dyn_cast<FunctionDecl>(v.decl)) {
    return IsHeld(code_.Defined(f));
  }
  return absl::c_any_of(code_.EntriesOf(llvm::cast<VarDecl>(v.decl)),
                        [&](const TableEntry &entry) {
                          return IsHeld(code_.Defined(entry.function));
                        });
}

// Whether `v`, which a variable of a function has, is what must be followed.
bool Follower::IsCarried(const State &s, const Val &v) {
  return IsHeld(v) || (v.kind == Kind::kPointer &&
                       s.bases.at(v.base).first + s.bases.at(v.base).taken > 0);
}

// Whether who is given `v` must be followed: it leads to a variable of a
// function that has a reference, or what must not be called by others.
bool Follower::Carries(const State &s, const Val &v) {
  return IsHeld(v) || absl::c_any_of(s.LocalsFrom(v), [&](int base) {
           return absl::c_any_of(s.CellsOf(base), [&](const auto &cell) {
             return IsCarried(s, cell.second);
           });
         });
}

// `v` goes where it is not followed: anybody may call what is in it.
void Follower::Escape(const Val &v) {
  if (!IsHeld(v)) {
    return;
  }
  if (const auto *f = llvm::dyn_cast<FunctionDecl>(v.decl)) {
    escaped_.insert(code_.Defined(f));
    return;
  }
  const auto *var = llvm::cast<VarDecl>(v.decl);
  bool files = IsRecord(var->getType(), "file_operations");
  for (const TableEntry &entry : code_.EntriesOf(var)) {
    const FunctionDecl *f = code_.Defined(entry.function);
    // The VFS calls these as CheckFiles has it.
    if (!(files && entry.field == "release") && IsHeld(f)) {
      escaped_.insert(f);
    }
  }
}

// --- Memory.

// What `field` of `cell`, the pointer to what an object sends, is loaded as.
void Follower::LoadSent(State &s, PathCell cell,
                        const clang::FieldDecl *absl_nonnull field,
                        Base &loaded) {
  int64_t at = cell.second - OffsetOf(field);
  Base &object = s.bases.at(cell.first);
  if (object.at.value_or(at) != at) {
    Refuse("it has two objects in one");
  }
  object.at = at;
  loaded.sent_by = cell.first;
}

void Follower::LoadRecord(const State &s, const Val &address,
                          const Expr *absl_nonnull lvalue) {
  if (Carries(s, address)) {
    Refuse(absl::StrCat("`", SourceText(*lvalue, Context()),
                        "` copies a struct with a reference in it"));
  }
}

Val Follower::Load(State &s, const Val &address,
                   const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kStatic) {
    return LoadStatic(address);
  }
  const clang::MemberExpr *member = MemberOf(lvalue);
  std::string field = member == nullptr ? "" : NameOfField(FieldOf(member));
  bool sent = field == code_.sent();
  if (lvalue->getType()->isRecordType()) {
    LoadRecord(s, address, lvalue);
    return {};
  }
  if (address.kind != Kind::kPointer) {
    if (sent) {
      Refuse(
          absl::StrCat("it loads ", field, " of memory that is not followed"));
    }
    return {};
  }
  PathCell cell = {address.base, address.n};
  if (auto it = s.cells.find(cell); it != s.cells.end()) {
    return it->second;
  }
  Base loaded;
  if (sent) {
    LoadSent(s, cell, FieldOf(member), loaded);
  }
  if (const Base &in = s.bases.at(address.base);
      in.zeroed || (sent && in.empty)) {
    return Val::Int(0);
  }
  bool local = s.IsLocal(address.base);
  bool object = code_.IsObject(lvalue->getType());
  if (object && MayHoldAt(s, cell, field)) {
    loaded.from = cell;
    loaded.field = field;
  }
  Val v = s.New(std::move(loaded));
  // Of memory, what a list leads to has no end.
  if (local || object || sent) {
    s.cells[cell] = v;
  }
  return v;
}

// What `sent`, the base of what an object sends, has is changed: only who has
// the reference that the object was made with may do that.
void Follower::Change(State &s, int sent, bool fills) {
  Base &object = s.bases.at(s.bases.at(sent).sent_by);
  if (object.ended || (object.allocated && !object.counted)) {
    return;
  }
  if (object.first == 0) {
    Refuse(absl::StrCat("it changes what ", code_.sent(),
                        " points to without the reference that the object was "
                        "made with"));
  }
  object.filled = fills || object.filled;
}

// `v` becomes what `object` sends.
void Follower::StoreSent(State &s, int object, const Val &v) {
  Base &to = s.bases.at(object);
  if (to.first == 0 && !to.ended && (!to.allocated || to.counted)) {
    Refuse(
        absl::StrCat("it stores in ", code_.sent(),
                     " without the reference that the object was made with"));
  }
  to.empty = v.IsZero();
  to.filled = false;
}

// `v`, which may be an object with the count, goes in a file.
void Follower::StoreInFile(State &s, const Val &v) {
  if (v.kind != Kind::kPointer || s.bases.at(v.base).first == 0) {
    Refuse(
        "it stores an object in a file without the reference that the object "
        "was made with");
    return;
  }
  if (s.bases.at(v.base).in_file) {
    Refuse("it stores one object in two files, or twice");
  }
  s.bases.at(v.base).in_file = true;
}

// What a store of `v` in memory that others may have comes to, but for that
// memory.
void Follower::StoreInMemory(State &s, const Val &address, const Val &v,
                             const std::string &name) {
  Escape(v);
  if (!IsHeld(v) && Carries(s, v)) {
    Refuse("it stores the address of a variable with a reference away");
  }
  int sent_by = s.bases.at(address.base).sent_by;
  if (int by = v.kind == Kind::kPointer ? s.bases.at(v.base).sent_by : -1;
      by >= 0 && by != sent_by && !s.bases.at(by).ended) {
    Refuse(absl::StrCat("it stores ", code_.sent(), " in other memory"));
  }
  if (sent_by >= 0) {
    Change(s, address.base, name == "fuse_args.opcode");
  }
  if (name == code_.sent()) {
    StoreSent(s, address.base, v);
  }
  // Who has the memory that is stored has the reference in it.
  if (v.kind == Kind::kPointer && v.base != address.base &&
      absl::c_any_of(s.stored, [&](const PathDebt &d) {
        return d.cell.first == v.base;
      })) {
    Settle(s);
  }
  // A pointer that is not known may be to the same memory.
  s.EraseCells([&](const auto &cell) {
    return cell.first.first != address.base && s.IsShared(cell.first.first);
  });
}

// `v` is in `cell`, which `name` is, where that field holds a reference.
void Follower::Hold(State &s, PathCell cell, const Val &v,
                    const std::string &name) {
  if (!code_.IsHolder(name)) {
    return;
  }
  std::erase_if(s.stored, [&](const PathDebt &d) { return d.cell == cell; });
  if (!v.IsZero()) {
    s.stored.push_back({.cell = cell,
                        .object = v.kind == Kind::kPointer ? v.base : -1,
                        .field = name});
  }
}

void Follower::Store(State &s, const Val &address, Val v, clang::QualType type,
                     const std::string &name) {
  if (address.kind != Kind::kPointer &&
      (code_.IsHolder(name) || name == code_.sent())) {
    Refuse(
        absl::StrCat("it stores in ", name, " of memory that is not followed"));
  }
  bool within = address.kind == Kind::kWithin;
  if (address.kind != Kind::kPointer && !within) {
    Escape(v);
    if (Carries(s, v)) {
      Refuse("it stores what leads to a reference away");
    }
    s.DropShared();
    return;
  }
  if (v.kind == Kind::kAny) {
    v = s.New();
  }
  if (!s.IsLocal(address.base)) {
    StoreInMemory(s, address, v, name);
  }
  int64_t end = address.n + SizeOf(type, Context());
  s.EraseCells([&](const auto &cell) {
    return cell.first.first == address.base &&
           (within || (cell.first.second < end &&
                       cell.first.second + kPointerSize > address.n));
  });
  if (within || type->isRecordType()) {
    s.bases.at(address.base).zeroed = false;
    return;
  }
  PathCell cell = {address.base, address.n};
  s.cells[cell] = v;
  Hold(s, cell, v, name);
}

// Others may have the memory from here on: each field that holds a reference
// must have one of this path's.
void Follower::Settle(State &s) {
  for (const PathDebt &d : s.stored) {
    if (d.object >= 0 && s.bases.at(d.object).taken > 0) {
      --s.bases.at(d.object).taken;
      s.cells.erase(d.cell);
    } else {
      Refuse(absl::StrCat("it stores an object in ", d.field,
                          " with no reference taken for it"));
    }
  }
  s.stored.clear();
}

// --- Expressions.

Val Follower::Unary(State &s, const clang::UnaryOperator *absl_nonnull e) {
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
      return v.kind == Kind::kInt ? Val::Int(-v.n) : Val{};
    default:
      if (e->isIncrementDecrementOp()) {
        Store(s, v, {}, e->getType(), "");
      }
      return {};
  }
}

Val Follower::Assign(State &s, const clang::BinaryOperator *absl_nonnull e) {
  Val v = s.Get(e->getRHS());
  if (v.kind == Kind::kAny) {
    v = s.New();
  }
  if (code_.GivesFile(e)) {
    StoreInFile(s, v);
  }
  const clang::MemberExpr *to = MemberOf(e->getLHS());
  Store(s, s.Get(e->getLHS()), v, e->getType(),
        to == nullptr ? "" : NameOfField(FieldOf(to)));
  return v;
}

Val Follower::Binary(State &s, const clang::BinaryOperator *absl_nonnull e) {
  if (e->getOpcode() == clang::BO_Assign) {
    return Assign(s, e);
  }
  Val left = s.Get(e->getLHS());
  Val right = s.Get(e->getRHS());
  if (e->isCompoundAssignmentOp()) {
    Store(s, left, {}, e->getType(), "");
    return {};
  }
  if (e->getOpcode() == clang::BO_Comma) {
    return right;
  }
  if (e->isEqualityOp()) {
    return Compare(s, left, right, e->getOpcode() == clang::BO_EQ);
  }
  if (e->isAdditiveOp() && left.kind == Kind::kPointer &&
      e->getLHS()->getType()->isPointerType()) {
    std::optional<int64_t> by = ConstantOf(e->getRHS(), Context());
    if (!by.has_value()) {
      return {.kind = Kind::kWithin, .base = left.base};
    }
    int64_t size = SizeOf(e->getLHS()->getType()->getPointeeType(), Context());
    left.n += (e->getOpcode() == clang::BO_Add ? *by : -*by) * size;
    return left;
  }
  Escape(left);
  Escape(right);
  return {};
}

Val Follower::Cast(State &s, const clang::CastExpr *absl_nonnull e) {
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
    case clang::CK_IntegralCast:
      // A narrower one may be 0 where it was not.
      return v.kind == Kind::kInt || SizeOf(e->getType(), Context()) >=
                                         SizeOf(from->getType(), Context())
                 ? v
                 : Val{};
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

Val Follower::Element(State &s,
                      const clang::ArraySubscriptExpr *absl_nonnull e) {
  Val v = s.Get(e->getBase());
  std::optional<int64_t> index = ConstantOf(e->getIdx(), Context());
  if (v.kind == Kind::kPointer && index.has_value()) {
    v.n += *index * SizeOf(e->getType(), Context());
    return v;
  }
  Escape(v);
  return v.base >= 0 ? Val{.kind = Kind::kWithin, .base = v.base} : Val{};
}

// Of a kind that has no rule: its operands go where they are not followed.
Val Follower::EvaluateOther(State &s, const Expr *absl_nonnull e) {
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

Val Follower::Evaluate(State &s, const Expr *absl_nonnull e) {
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

void Follower::InitialiseField(State &s, PathCell record,
                               const clang::FieldDecl *absl_nonnull field,
                               const Expr *absl_nonnull e) {
  PathCell to = {record.first, record.second + OffsetOf(field)};
  Initialise(s, to, e);
  if (auto it = s.cells.find(to); it != s.cells.end()) {
    Hold(s, to, it->second, NameOfField(field));
  }
}

void Follower::Initialise(State &s, PathCell to, const Expr *absl_nonnull e) {
  const auto *list = llvm::dyn_cast<clang::InitListExpr>(e->IgnoreParens());
  if (list == nullptr) {
    InitialiseOne(s, to, e);
    return;
  }
  if (list->getType()->isScalarType()) {
    InitialiseOne(s, to, list->getInit(0));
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

void Follower::Declare(State &s, const VarDecl *absl_nonnull var) {
  // A new one each time (C11 6.2.4p6).
  s.frames.back().locals.erase(var);
  int base = s.LocalOf(var);
  if (var->hasInit()) {
    s.bases.at(base).zeroed = !var->getType()->isScalarType();
    Initialise(s, {base, 0}, var->getInit());
  }
}

// --- Calls.

// Memory is freed: a reference it held was dropped by who frees it.
void Follower::Free(State &s, const Val &v) {
  if (v.kind != Kind::kPointer || s.IsLocal(v.base)) {
    return;
  }
  std::erase_if(s.unfreed, [&](const PathDebt &d) {
    bool freed = d.cell.first == v.base && d.cell.second >= v.n;
    if (freed) {
      demanded_.insert(d.field);
    }
    return freed;
  });
  if (s.bases.at(v.base).sent_by >= 0) {
    Change(s, v.base, /*fills=*/false);
  }
  if (s.bases.at(v.base).at == v.n) {
    End(s.bases.at(v.base));
  }
  s.EraseCells([&](const auto &cell) { return cell.first.first == v.base; });
}

// One reference to `object` is dropped.
Follower::Outcomes Follower::Drop(State s, int object) {
  Base &b = s.bases.at(object);
  if (b.first > 0 && (b.filled || b.empty)) {
    b.first = 0;
    b.dropped = true;
  } else if (b.taken > 0) {
    --b.taken;
  } else if (b.from.has_value()) {
    s.unfreed.push_back({.cell = *b.from, .object = object, .field = b.field});
    b.from.reset();
  } else if (b.first > 0) {
    Refuse(
        "it drops the reference the object was made with, and made no request "
        "of what is sent before");
  } else {
    Refuse("it drops a reference that was not taken for it");
  }
  State ended = s;
  ended.bases.at(object).ended = true;
  Outcomes out;
  out.push_back({.state = std::move(ended), .returned = Val::Int(1)});
  out.push_back({.state = std::move(s), .returned = Val::Int(0)});
  return out;
}

Follower::Outcomes Follower::CallCount(
    State s, std::string_view name, Val object,
    const clang::MemberExpr *absl_nonnull count,
    const CallExpr *absl_nonnull e) {
  Outcomes out;
  if (name == "refcount_read") {
    out.push_back({.state = std::move(s)});
    return out;
  }
  if (object.kind != Kind::kPointer || s.IsLocal(object.base)) {
    Refuse("it counts a reference to an object that is not followed");
    return out;
  }
  object.n -= OffsetOf(FieldOf(count));
  Base &b = s.bases.at(object.base);
  if (b.at.value_or(object.n) != object.n) {
    Refuse("it counts references to two objects in one");
  }
  b.at = object.n;
  if (name == "refcount_dec_and_test") {
    return Drop(std::move(s), object.base);
  }
  if (name == "refcount_inc") {
    b.taken = std::min(b.taken + 1, kMaxTaken);
  } else {
    if (!b.allocated || b.counted || ConstantOf(e->getArg(1), Context()) != 1) {
      Refuse(
          "it sets the count of an object that it did not make, or not to 1");
    }
    b.counted = true;
    b.first = 1;
  }
  out.push_back({.state = std::move(s)});
  return out;
}

// Where it returns 0 the VFS releases the file, and has its reference.
Follower::Outcomes Follower::FinishOpen(State s,
                                        const std::vector<Val> &arguments) {
  CallOther(s, arguments);
  State opened = s;
  for (auto &[id, b] : opened.bases) {
    b.first = b.in_file ? 0 : b.first;
  }
  for (auto &[id, b] : s.bases) {
    b.in_file = false;
  }
  Outcomes out;
  out.push_back({.state = std::move(opened), .returned = Val::Int(0)});
  out.push_back({.state = std::move(s), .returned = Val::NonZero()});
  return out;
}

// The memory that who is given `arguments` has, where what variables of
// functions have is no more known.
absl::btree_set<int> Give(State &s, const std::vector<Val> &arguments) {
  absl::btree_set<int> given;
  for (const Val &v : arguments) {
    if (HasBase(v)) {
      given.insert(v.base);
    }
    for (int base : s.LocalsFrom(v)) {
      for (const auto &[cell, in] : s.CellsOf(base)) {
        if (HasBase(in)) {
          given.insert(in.base);
        }
        s.cells.erase(cell);
      }
      s.bases.at(base).zeroed = false;
    }
  }
  return given;
}

// A call of a function that is not followed: it may store in what it is given,
// and others may run.
Val Follower::CallOther(State &s, const std::vector<Val> &arguments) {
  Settle(s);
  for (int base : Give(s, arguments)) {
    if (int by = s.bases.at(base).sent_by; by >= 0) {
      Change(s, base, /*fills=*/false);
      s.bases.at(by).filled = s.bases.at(by).ended;
    }
  }
  s.DropShared();
  return s.New();
}

// The value of a call of `name`, one of linux/err.h's of a pointer; nothing
// when it is none.
std::optional<Val> ErrorCall(const State &s, std::string_view name,
                             const Val &v) {
  if (name == "ERR_PTR") {
    return v.IsZero() ? v : Val{.kind = Kind::kError};
  }
  if (name != "IS_ERR" && name != "PTR_ERR_OR_ZERO" && name != "PTR_ERR") {
    return std::nullopt;
  }
  if (v.kind == Kind::kError) {
    return Val::NonZero();
  }
  bool object = v.kind == Kind::kPointer &&
                (s.bases.at(v.base).at == v.n || s.bases.at(v.base).allocated);
  return name != "PTR_ERR" && (v.IsZero() || (object && s.Truth(v) == true))
             ? Val::Int(0)
             : Val{};
}

std::optional<Follower::Outcomes> Follower::CallKnown(
    State &s, std::string_view name, const CallExpr *absl_nonnull e,
    const std::vector<Val> &arguments) {
  auto one = [&](Val v) {
    Outcomes out;
    out.push_back({.state = std::move(s), .returned = v});
    return out;
  };
  if (name == "__builtin_expect") {
    return one(arguments[0]);
  }
  if (IsZeroedAllocation(name)) {
    return one(s.New({.zeroed = true, .allocated = true}));
  }
  if (name == "finish_open") {
    return FinishOpen(std::move(s), arguments);
  }
  if (name == "kfree") {
    Free(s, arguments[0]);
    return one({});
  }
  if (IsCountCall(name)) {
    const clang::MemberExpr *member = CountIn(e);
    return member != nullptr && NameOfField(FieldOf(member)) == code_.count()
               ? std::optional(
                     CallCount(std::move(s), name, arguments[0], member, e))
               : std::nullopt;
  }
  if (arguments.size() == 1) {
    if (std::optional<Val> v = ErrorCall(s, name, arguments[0])) {
      return one(*v);
    }
  }
  return std::nullopt;
}

Follower::Outcomes Follower::Call(State s, const CallExpr *absl_nonnull e) {
  std::vector<Val> arguments;
  absl::c_transform(e->arguments(), std::back_inserter(arguments),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const FunctionDecl *callee = e->getDirectCallee();
  if (Val v = s.Get(e->getCallee()); v.kind == Kind::kStatic) {
    callee = llvm::dyn_cast<FunctionDecl>(v.decl);
  }
  if (callee != nullptr) {
    if (auto known = CallKnown(s, NameOf(callee), e, arguments)) {
      return *std::move(known);
    }
  }
  const FunctionDecl *body = code_.Defined(callee);
  bool carries =
      absl::c_any_of(arguments, [&](const Val &v) { return Carries(s, v); });
  bool frees = absl::c_any_of(s.unfreed, [&](const PathDebt &d) {
    return absl::c_any_of(arguments, [&](const Val &v) {
      return v.kind == Kind::kPointer && v.base == d.cell.first;
    });
  });
  if (body != nullptr && (carries || frees || IsHeld(body) ||
                          (code_.IsRelevant(body) && StatusOf(body).gave))) {
    return Run(body, arguments, std::move(s));
  }
  if (carries) {
    Refuse(absl::StrCat(
        "it gives a function or a reference that is not its own matter to ",
        callee == nullptr ? "a function that is not known"
                          : std::string(NameOf(callee)),
        ", whose source is not here"));
  }
  Val returned = CallOther(s, arguments);
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

// --- Functions.

std::vector<State> Follower::StepExpression(State s, const Expr *absl_nonnull e,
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

void Follower::StepAssembly(State &s,
                            const clang::AsmStmt *absl_nonnull assembly) {
  std::vector<Val> given;
  for (const Stmt *child : assembly->children()) {
    if (const Expr *operand = ExprIn(child)) {
      given.push_back(s.Get(operand));
      s.frames.back().values.erase(operand->IgnoreParens());
    }
  }
  if (absl::c_any_of(given, [&](const Val &v) { return Carries(s, v); })) {
    Refuse("it gives a reference to assembly");
  }
  CallOther(s, given);
}

// Runs one element of a block.
std::vector<State> Follower::Step(State s, const Stmt *absl_nonnull stmt,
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
std::vector<State> Follower::RunBlock(State s, const clang::CFGBlock &block,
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
        absl::c_move(Step(std::move(one), stmt->getStmt(), body),
                     std::back_inserter(after));
        continue;
      }
      if (element.getAs<clang::CFGCleanupFunction>()) {
        CallOther(one, {});
      }
      after.push_back(std::move(one));
    }
    states = std::move(after);
  }
  return states;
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
      s.cells[{base, 0}] =
          arguments[i].kind == Kind::kAny ? s.New() : arguments[i];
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

// Where `s` goes from the end of `block`.
std::vector<std::pair<State, const clang::CFGBlock *>> Leave(
    State s, const clang::CFGBlock &block) {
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
  bool either = GoesEitherWay(block);
  bool first = true;
  for (const clang::CFGBlock::AdjacentBlock &next : block.succs()) {
    State taken = s;
    if (next.getReachableBlock() != nullptr &&
        (!either || taken.Learn(v, first))) {
      to.emplace_back(std::move(taken), next.getReachableBlock());
    }
    first = false;
  }
  return to;
}

Follower::Outcomes Follower::Run(const FunctionDecl *absl_nonnull f,
                                 const std::vector<Val> &arguments, State s) {
  std::unique_ptr<PathBody> &body = bodies_[f];
  if (body == nullptr) {
    body = PathBodyOf(f);
  }
  const PathBody &code = *body;
  if (absl::c_linear_search(running_, f) || code.cfg == nullptr) {
    Refuse(absl::StrCat("it calls ", code_.WhereOf(f),
                        ", which calls it, or of which Clang builds no CFG"));
    return {};
  }
  running_.push_back(f);
  Enter(s, f, arguments);
  Outcomes outcomes;
  absl::flat_hash_set<std::string> seen;
  std::vector<std::pair<State, const clang::CFGBlock *>> work;
  work.emplace_back(std::move(s), &code.cfg->getEntry());
  // Once it is known that it is not alone there is no more to learn: what this
  // leads to is run again by who follows it (Report).
  while (!work.empty() && refusals_->empty()) {
    auto [state, block] = std::move(work.back());
    work.pop_back();
    Forget(state, code.live.at(block));
    state.Rename();
    if (!seen.insert(absl::StrCat(block->getBlockID(), " ", state.Key()))
             .second) {
      continue;
    }
    if (block == &code.cfg->getExit()) {
      Val returned = Return(state);
      outcomes.push_back({.state = std::move(state), .returned = returned});
      continue;
    }
    for (State &one : RunBlock(std::move(state), *block, code)) {
      absl::c_move(Leave(std::move(one), *block), std::back_inserter(work));
    }
  }
  running_.pop_back();
  return outcomes;
}

// Runs `f`, of which nothing but what `known` says is known.
Follower::Status Follower::Alone(const FunctionDecl *absl_nonnull f,
                                 Known known) {
  Status status;
  absl::btree_set<std::string> *outer =
      std::exchange(refusals_, &status.refused);
  std::vector<const FunctionDecl *> outside = std::exchange(running_, {});
  int steps = std::exchange(steps_, 0);
  State s;
  std::vector<Val> arguments(f->getNumParams());
  absl::c_generate(arguments, [&] { return s.New(); });
  known(s, arguments);
  Outcomes outcomes = Run(f, arguments, std::move(s));
  running_.push_back(f);
  for (Outcome &one : outcomes) {
    Escape(one.returned);
    Settle(one.state);
    if (!one.state.unfreed.empty()) {
      Refuse(absl::StrCat("it drops the reference that ",
                          one.state.unfreed[0].field,
                          " holds, and does not free the memory it is in"));
    }
    if (IsClosed(one.state) && one.state.Truth(one.returned) != true) {
      Refuse("it drops the reference that its file has, and may return 0");
    }
    status.gave = status.gave || one.state.gave || HasReference(one.state);
  }
  status.alone = status.refused.empty();
  running_ = std::move(outside);
  refusals_ = outer;
  steps_ = steps;
  return status;
}

const Follower::Status &Follower::StatusOf(const FunctionDecl *absl_nonnull f) {
  auto [it, is_new] = statuses_.try_emplace(f);
  if (is_new) {
    // While it runs it is one to follow, which finds that it calls itself.
    it->second = std::make_unique<Status>();
    Status status = Alone(f, [](State &, const std::vector<Val> &) {});
    *statuses_.at(f) = std::move(status);
  }
  return *statuses_.at(f);
}

// NOLINTEND(misc-no-recursion)

// --- What it comes to.

// What the VFS calls `release` for (the header).
void Follower::CheckFile(const VarDecl *absl_nonnull operations) {
  for (const TableEntry &entry : code_.EntriesOf(operations)) {
    const FunctionDecl *f = code_.Defined(entry.function);
    if (entry.field != "release" || !IsHeld(f)) {
      continue;
    }
    int64_t at = 0;
    for (const clang::FieldDecl *field :
         RecordOf(f->getParamDecl(1)->getType())->getDefinition()->fields()) {
      at = field->getName() == "private_data" ? OffsetOf(field) : at;
    }
    RefuseAs(Alone(f, [&](State &s, const std::vector<Val> &arguments) {
      s.bases.at(arguments[1].base).own = true;
      s.cells[{arguments[1].base, at}] =
          s.New({.nonzero = true, .at = 0, .first = 1});
    }));
  }
}

void Follower::CheckFiles() {
  for (const VarDecl *var : code_.tables()) {
    std::span<const TableEntry> entries = code_.EntriesOf(var);
    auto has = [&](std::string_view field) {
      return absl::c_any_of(entries, [&](const TableEntry &entry) {
        return entry.field == field;
      });
    };
    // do_dentry_open refuses O_DIRECT once the file counts as opened.
    if (IsRecord(var->getType(), "address_space_operations") &&
        has("writepages") && !has("direct_IO")) {
      refused_.insert(
          absl::StrCat(code_.WhereOf(var),
                       ": it has no direct_IO, so that finish_open may fail "
                       "for a file that is released"));
    }
    if (IsRecord(var->getType(), "file_operations")) {
      CheckFile(var);
    }
  }
}

// The functions that somebody who is followed leads to, whose refusals have
// theirs, or that a table has, which Escape has said who calls.
absl::flat_hash_set<const FunctionDecl *> Follower::LedTo() {
  absl::flat_hash_set<const FunctionDecl *> led;
  std::vector<const FunctionDecl *> work;
  auto lead = [&](const FunctionDecl *absl_nullable f) {
    if (code_.IsRelevant(f) && led.insert(f).second) {
      work.push_back(f);
    }
  };
  for (const VarDecl *var : code_.tables()) {
    for (const TableEntry &entry : code_.EntriesOf(var)) {
      lead(code_.Defined(entry.function));
    }
  }
  for (const FunctionDecl *f : code_.functions()) {
    if (!IsHeld(f)) {
      lead(f);
    }
  }
  while (!work.empty()) {
    const FunctionDecl *f = work.back();
    work.pop_back();
    for (const Stmt *s : code_.StatementsOf(f)) {
      if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s)) {
        lead(code_.Defined(llvm::dyn_cast<FunctionDecl>(ref->getDecl())));
      }
    }
  }
  return led;
}

// Why the count is not what it must be: a function that drops what is not its
// own must be called by those that are followed alone.
void Follower::Report() {
  absl::flat_hash_set<const clang::Decl *> named;
  for (const FunctionDecl *f : code_.functions()) {
    for (const Stmt *s : code_.StatementsOf(f)) {
      if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s)) {
        named.insert(ref->getDecl()->getCanonicalDecl());
      }
    }
  }
  for (const VarDecl *var : code_.tables()) {
    if (!named.contains(var)) {
      Escape({.kind = Kind::kStatic, .decl = var});
    }
  }
  absl::flat_hash_set<const FunctionDecl *> led = LedTo();
  for (const FunctionDecl *f : code_.functions()) {
    if (IsHeld(f) && (escaped_.contains(f) || !led.contains(f))) {
      RefuseAs(StatusOf(f));
    }
  }
}

References Follower::Follow() {
  refused_ = code_.refused();
  // Each round has the holders that the one before found.
  for (bool more = refused_.empty(); more;) {
    code_.SetHolders(demanded_);
    refused_ = code_.Unfollowed();
    statuses_.clear();
    escaped_.clear();
    for (const FunctionDecl *f : code_.functions()) {
      IsHeld(f);
    }
    CheckFiles();
    Report();
    more = demanded_ != code_.holders();
  }
  return {.held_in = {demanded_.begin(), demanded_.end()},
          .refused = {refused_.begin(), refused_.end()}};
}

}  // namespace

References FollowReferences(const clang::FieldDecl *absl_nonnull count,
                            std::span<clang::ASTContext *const> units,
                            std::span<clang::ASTContext *const> callers,
                            std::string_view root, int max_steps) {
  return Follower(CountedCode(count, units, callers, root), max_steps).Follow();
}

}  // namespace dcfs
