// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/end_runner.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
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
#include "absl/log/die_if_null.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/bit_ops.h"
#include "kernel/extract/end_gate.h"
#include "kernel/extract/end_numbers.h"
#include "kernel/extract/end_state.h"
#include "kernel/extract/end_steady.h"
#include "kernel/extract/end_unproved.h"
#include "kernel/extract/kernel_functions.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::BinaryOperator;
using clang::CallExpr;
using clang::CastExpr;
using clang::CFGBlock;
using clang::DeclRefExpr;
using clang::Expr;
using clang::FunctionDecl;
using clang::MemberExpr;
using clang::QualType;
using clang::Stmt;
using clang::UnaryOperator;
using clang::VarDecl;
using Kind = EndValue::Kind;

constexpr std::string_view kEnd = "fuse_args.end";
constexpr std::string_view kArgsOfRequest = "fuse_req.args";
// For Runner::SetForOthers: each flag.
constexpr std::string_view kAnyFlag = "fuse_args.*";
// The states of one function, for one state it is called in.
constexpr size_t kMostStates = 20000;
// What one field that is not one place may be (Walk::AddMaybe).
constexpr int kMostInField = 16;

using ParentMap = absl::flat_hash_map<const Stmt *, const Stmt *>;

EndValue Number(bool is_nonzero) {
  return {.kind = is_nonzero ? Kind::kNonZero : Kind::kZero};
}

// Whether `value`, of a number or a pointer, is other than 0.
std::optional<bool> TruthOf(const EndValue &value, const EndState &state) {
  if (value.Is(Kind::kNull) || value.Is(Kind::kZero)) {
    return false;
  }
  if (value.Is(Kind::kUnknown) || IsNatural(value)) {
    return std::nullopt;
  }
  if (!value.HasObject()) {
    return true;
  }
  const EndObject &object = state.heap[static_cast<size_t>(value.object)];
  if (value.Is(Kind::kEnd)) {
    // Of arguments that this path alone has, `end` was only set to a function.
    return object.end_set ? std::nullopt : std::optional(false);
  }
  return object.maybe_null ? std::nullopt : std::optional(true);
}

EndValue FromTruth(std::optional<bool> truth) {
  return truth.has_value() ? Number(*truth) : EndValue{};
}

// What is known of a function's body, whatever state it is run in.
struct EndBody {
  const FuseFunction *absl_nonnull f;
  absl_nonnull std::unique_ptr<PathBody> path;
  ParentMap parent = {};
  absl::flat_hash_set<const VarDecl *> addressed = {};  // scalars, by `&x`
  // The expressions of a block before it whose value may still be used, at the
  // start of each block.
  absl::flat_hash_map<const CFGBlock *, absl::flat_hash_set<const Expr *>>
      live_operands = {};
};

// What `s`, a part of a CFG, uses the operands of: itself, but for a
// declaration, which Clang may have made one of its own for each variable.
std::vector<const Stmt *> UsersIn(const Stmt *absl_nonnull s) {
  const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s);
  if (declared == nullptr) {
    return {s};
  }
  std::vector<const Stmt *> users = {s};
  for (const clang::Decl *d : declared->decls()) {
    // A CFG has no other declaration.
    if (const Expr *init = llvm::cast<VarDecl>(d)->getInit(); init != nullptr) {
      users.push_back(init);
    }
  }
  return users;
}

// The expressions that each block makes the value of, and that it uses.
struct OperandUses {
  absl::flat_hash_map<const CFGBlock *, absl::flat_hash_set<const Expr *>> made;
  // Of those that the block did not make before.
  absl::flat_hash_map<const CFGBlock *, absl::flat_hash_set<const Expr *>> used;
};

// The blocks that run each statement.
using RunIn = absl::flat_hash_map<const Stmt *, std::vector<const CFGBlock *>>;

// What `block` runs. The one other element is the cleanup function of a variable
// (path_body.cc's options), and the gate lets no variable of a tracked type have
// one (IsCleanupKnown). It is run as one of which nothing is known (LiveWith).
std::vector<const Stmt *absl_nonnull> StatementsIn(const CFGBlock &block) {
  std::vector<const Stmt *absl_nonnull> statements;
  for (const clang::CFGElement &element : block) {
    if (auto s = element.getAs<clang::CFGStmt>()) {
      statements.push_back(s->getStmt());
    }
  }
  return statements;
}

void FindMade(const CFGBlock &block, OperandUses &uses, RunIn &run_in) {
  absl::flat_hash_set<const Expr *> &made = uses.made[&block];
  for (const Stmt *s : StatementsIn(block)) {
    for (const Stmt *user : UsersIn(s)) {
      run_in[user].push_back(&block);
    }
    if (const auto *e = llvm::dyn_cast<Expr>(s)) {
      made.insert(e->IgnoreParens());
    }
  }
  if (const auto *condition =
          llvm::dyn_cast_or_null<Expr>(block.getLastCondition())) {
    made.insert(condition->IgnoreParens());
  }
}

// The link of a list that is `at` bytes into `outer`.
std::string LinkIn(const clang::RecordDecl *absl_nonnull outer, int64_t at) {
  return absl::StrCat(outer->getName().str(), "+", at);
}

// The link whose address `e` takes; empty where it takes that of none.
std::string LinkAt(const Expr *absl_nonnull e) {
  const Expr *link = AddressedBy(e);
  const clang::FieldDecl *field = nullptr;
  int64_t at = 0;
  for (const clang::MemberExpr *m = link == nullptr ? nullptr : MemberOf(link);
       m != nullptr; m = m->isArrow() ? nullptr : MemberOf(m->getBase())) {
    field = FieldOf(m);
    at += OffsetOf(field);
  }
  return field == nullptr ? "" : LinkIn(field->getParent(), at);
}

// Who uses what `e` makes: each statement around it that is run.
void FindUsed(const Expr *absl_nonnull e, const RunIn &run_in,
              const ParentMap &parent, OperandUses &uses) {
  for (auto up = parent.find(e); up != parent.end();
       up = parent.find(up->second)) {
    auto users = run_in.find(up->second);
    if (users == run_in.end()) {
      continue;
    }
    for (const CFGBlock *block : users->second) {
      // A block makes the operands of a statement before it runs that.
      if (!uses.made[block].contains(e)) {
        uses.used[block].insert(e);
      }
    }
  }
}

OperandUses UsesOfOperands(const clang::CFG &cfg, const ParentMap &parent) {
  RunIn run_in;
  OperandUses uses;
  for (const CFGBlock *block : cfg) {
    FindMade(*block, uses, run_in);
  }
  absl::flat_hash_set<const Expr *> all;
  for (const auto &[block, made] : uses.made) {
    all.insert(made.begin(), made.end());
  }
  for (const Expr *e : all) {
    FindUsed(e, run_in, parent, uses);
  }
  return uses;
}

// Finds EndBody::live_operands.
void FindLiveOperands(EndBody &body) {
  // Clang builds one of all that is C (kinds.cc).
  OperandUses uses =
      UsesOfOperands(*ABSL_DIE_IF_NULL(body.path->cfg), body.parent);
  std::vector<std::pair<const CFGBlock *, const Expr *>> work;
  auto live = [&](const CFGBlock *absl_nonnull block, const Expr *absl_nonnull e) {
    if (body.live_operands[block].insert(e).second) {
      work.emplace_back(block, e);
    }
  };
  for (const auto &[block, used] : uses.used) {
    for (const Expr *e : used) {
      live(block, e);
    }
  }
  while (!work.empty()) {
    auto [block, e] = work.back();
    work.pop_back();
    for (const CFGBlock::AdjacentBlock &before : block->preds()) {
      if (const CFGBlock *from = before.getReachableBlock();
          from != nullptr && !uses.made[from].contains(e)) {
        live(from, e);
      }
    }
  }
}

// A function, and the state it is called in: what it is given, and the objects
// that this leads to.
struct EndCall {
  const FuseFunction *absl_nonnull f;
  std::vector<EndValue> args = {};
  std::vector<EndObject> heap = {};
};

struct EndOutcome {
  EndValue result = {};
  // The objects of the call, as they are now, and then new ones.
  std::vector<EndObject> heap = {};
};

struct EndRun {
  EndCall call;
  absl::btree_map<std::string, EndOutcome> outcomes = {};
  absl::btree_set<size_t> callers = {};
  bool queued = false;
  // The first function that calls it so, and those that led there.
  std::string called_by = {};
};

// Where an lvalue is.
struct EndPlace {
  enum class Kind { kUnknown, kVariable, kCell, kField, kWhole };
  Kind kind = Kind::kUnknown;
  const VarDecl *absl_nullable variable = nullptr;
  EndValue base = {};  // the struct
  const clang::FieldDecl *absl_nullable field = nullptr;

  std::string FieldName() const {
    const clang::FieldDecl *known = field;
    return known == nullptr ? "" : NameOfField(known);
  }
};

// Whether TRACE_EVENT writes `f`, and it only reads (end_gate.h): what it is
// given the address of is const.
bool IsOfTrace(const FuseFunction &f) {
  return MacroAround(*f.decl->getBody(), f.decl->getASTContext()) ==
             "TRACE_EVENT" &&
         absl::c_none_of(
             f.decl->parameters(), [](const clang::ParmVarDecl *absl_nonnull p) {
               return p->getType()->isPointerType() &&
                      RecordOf(p->getType()) != nullptr &&
                      p->getType()->getPointeeType().getCanonicalType()
                              .getUnqualifiedType() ==
                          p->getType()->getPointeeType().getCanonicalType();
             });
}

bool IsFuseArgsPointer(QualType type) {
  return type->isPointerType() && IsRecord(type->getPointeeType(), "fuse_args");
}

bool IsStruct(QualType type) {
  return type.getCanonicalType()->isRecordType();
}

// The structs that end_gate.cc lets have the address of a part of arguments.
constexpr std::array<std::string_view, 2> kSlots = {"fuse_arg", "fuse_in_arg"};

bool IsSlot(std::string_view record) {
  return absl::c_linear_search(kSlots, record);
}

// Whether `type` is one of kSlots, or points to one.
bool LeadsToSlot(QualType type) {
  const clang::RecordDecl *record = type.isNull() ? nullptr : RecordOf(type);
  return record != nullptr && IsSlot(RecordKey(record));
}

// Whether `type` is a struct that a list or a tree is made of, or points to one.
bool IsLink(QualType type) {
  constexpr std::array<std::string_view, 4> kLinks = {
      "list_head", "hlist_node", "llist_node", "rb_node"};
  const clang::RecordDecl *record = RecordOf(type);
  return record != nullptr &&
         absl::c_linear_search(kLinks, std::string_view(record->getName()));
}

// A struct, and how many of it there are.
struct Counted {
  const clang::RecordDecl *absl_nonnull record;
  int times;
};

// The structs that `field` has by value: none, or one for an array of any.
std::optional<Counted> StructIn(const clang::FieldDecl &field, int times) {
  QualType type = field.getASTContext().getBaseElementType(field.getType());
  const clang::RecordDecl *record = type->getAsRecordDecl();
  if (record == nullptr) {
    return std::nullopt;
  }
  return Counted{.record = record->getDefinition(),
                 .times = field.getType()->isArrayType() ? 2 : times};
}

// Whether there is a pointer in `field`.
bool HasPointer(const clang::FieldDecl &field) {
  std::vector<const clang::FieldDecl *> work = {&field};
  while (!work.empty()) {
    const clang::FieldDecl *each = work.back();
    work.pop_back();
    if (std::optional<Counted> in = StructIn(*each, 1)) {
      for (const clang::FieldDecl *inner : in->record->fields()) {
        work.push_back(inner);
      }
    } else if (each->getType()->isPointerType() ||
               each->getType()->isArrayType()) {
      return true;
    }
  }
  return false;
}

// How many there are in `record` of each field and, by its name, of each struct
// in it: 2 for more, as where they are in an array or overlap another pointer.
absl::flat_hash_map<std::string, int> CountFields(
    const clang::RecordDecl *absl_nonnull record) {
  absl::flat_hash_map<std::string, int> count;
  std::vector<Counted> work = {{.record = record->getDefinition(), .times = 1}};
  while (!work.empty()) {
    Counted each = work.back();
    work.pop_back();
    bool overlaps =
        each.record->isUnion() &&
        absl::c_count_if(each.record->fields(),
                         [](const clang::FieldDecl *absl_nonnull field) {
                           return HasPointer(*field);
                         }) > 1;
    for (const clang::FieldDecl *field : each.record->fields()) {
      int times = overlaps ? 2 : each.times;
      count[NameOfField(field)] += times;
      if (std::optional<Counted> in = StructIn(*field, times)) {
        count[RecordKey(in->record)] += in->times;
        work.push_back(*in);
      }
    }
  }
  return count;
}

// The key in EndObject::fields of what `name` may have, one of more values.
constexpr char kMaybe = '#';
std::string MaybeKey(const std::string &name) {
  return name + std::string(1, kMaybe);
}

bool IsScalarNumber(QualType type) {
  return type->isIntegralOrEnumerationType();
}

// `value` as what the object of it is, whatever part it is the address of.
EndValue Whole(EndValue value) {
  if (value.Is(Kind::kObject)) {
    value.decl = nullptr;
  }
  return value;
}

// What a pointer of another type than those of Runner::IsFollowed leads to.
EndObject OfUnknownType(bool inside) {
  return {.maybe_null = true, .maybe_error = true, .inside = inside};
}

// Whether `value` may be an address in arguments that others have.
bool IsInside(const EndValue &value, const EndState &state) {
  return value.Is(Kind::kObject) &&
         state.heap[static_cast<size_t>(value.object)].inside;
}

// The field that `value` is the address of; null where that is not known.
const clang::FieldDecl *absl_nullable PartOf(const EndValue &value) {
  return value.Is(Kind::kObject)
             ? llvm::dyn_cast_or_null<clang::FieldDecl>(value.decl)
             : nullptr;
}

// Whether an lvalue of the type `one` is all of one of the type `other`. They
// may be of two units.
bool IsSameType(QualType one, QualType other) {
  return one.getCanonicalType().getUnqualifiedType().getAsString() ==
         other.getCanonicalType().getUnqualifiedType().getAsString();
}

// Puts `to` wherever `state` has `value`.
void Replace(const EndValue &value, const EndValue &to, EndState &state) {
  EndValue was = value;
  auto replace = [&](EndValue &each) {
    if (each == was) {
      each = to;
    }
  };
  for (auto &[variable, each] : state.variables) {
    replace(each);
  }
  for (auto &[operand, each] : state.operands) {
    replace(each);
  }
  for (EndObject &object : state.heap) {
    for (auto &[name, each] : object.fields) {
      replace(each);
    }
    replace(object.sent);
  }
}

class Runner {
 public:
  Runner(const FuseProgram &ours, const FuseProgram &outside,
         const TrackedTypes &types, const absl::btree_set<std::string> &counted,
         int64_t finished,
         const absl::flat_hash_set<const CallExpr *> &error_calls,
         const UnprovedFacts &unproved, bool is_steady,
         const absl::btree_set<std::string> &set_for_others)
      : ours_(ours),
        outside_(outside),
        types_(types),
        counted_(counted),
        finished_(finished),
        error_calls_(error_calls),
        unproved_(unproved),
        is_steady_(is_steady),
        set_for_others_(set_for_others) {
    for (const clang::RecordDecl *record : types.all_records()) {
      std::string name = RecordKey(record);
      if (!absl::c_any_of(counted, [&](const std::string &count) {
            return count.substr(0, count.find('.')) == name;
          })) {
        continue;
      }
      for (const clang::FieldDecl *field : record->fields()) {
        if (field->getType()->isPointerType() &&
            types.HasValBit(field->getType(), kEndArgsBit)) {
          kept_clean_.insert(NameOfField(field));
        }
      }
    }
  }

  EndRuns Run();

  // The run of `call`, which is new or not. `caller` waits for what it gives.
  const EndRun &RunOf(EndCall call, std::optional<size_t> caller);
  const EndBody &BodyOf(const FuseFunction &f);
  // The function with a body that `decl` is, of fs/fuse or fs/iomap.
  const FuseFunction *absl_nullable Find(
      const FunctionDecl *absl_nonnull decl) const {
    const FuseFunction *found = ours_.Ours(decl);
    return found != nullptr ? found : outside_.Ours(decl);
  }
  bool Touches(const FuseFunction &f);
  void AddRoot(const clang::Decl *absl_nonnull decl);
  void AddEnd(const FunctionDecl *absl_nonnull decl);
  bool IsEnd(const FuseFunction &f) const { return ends_.contains(&f); }
  // With how the state came about, but for what is refused already.
  void Refuse(const std::string &where, const std::string &why,
              std::string_view called_by) {
    if (seen_.insert(absl::StrCat(where, ": ", why)).second) {
      result_.refusals.insert({where, absl::StrCat(why, called_by)});
    }
  }
  EndValue ConstantValue(const Expr *absl_nonnull e, const ASTContext &context);
  // Whether a path may take `flag` for 0 where it did not see it set.
  bool IsSetByOwners(std::string_view flag) const {
    return !set_for_others_.contains(flag) &&
           !set_for_others_.contains(kAnyFlag);
  }
  // `flag` may be set in arguments that others have.
  void SetForOthers(const std::string &flag) { found_set_.insert(flag); }
  // The flags of SetForOthers.
  const absl::btree_set<std::string> &found_set() const { return found_set_; }

  // Whether `name` is kSteadyField, and is steady.
  bool IsSteady(std::string_view name) const {
    return is_steady_ && name == kSteadyField &&
           !set_for_others_.contains(kSteadyField);
  }
  // Whether the path has an object for what a pointer to `type` points to.
  bool IsFollowed(QualType type) const {
    return types_.IsNonCbTracked(type) || LeadsToSlot(type) ||
           (is_steady_ && LeadsToSteady(type));
  }
  const UnprovedFacts &unproved() const { return unproved_; }

  const FuseProgram &ours() const { return ours_; }
  const TrackedTypes &types() const { return types_; }
  int64_t finished() const { return finished_; }
  bool IsErrorCall(const CallExpr &call) const {
    return error_calls_.contains(&call);
  }
  bool IsCount(const std::string &field) const {
    return counted_.contains(field);
  }
  // Whether others only see arguments without `end` in `field`.
  bool IsKeptClean(const std::string &field) const {
    return kept_clean_.contains(field);
  }
  // The name of the struct that `type` is, whose fields HasOne then knows.
  std::string RecordNameOf(QualType type) {
    const clang::RecordDecl *record = ABSL_DIE_IF_NULL(RecordOf(type));
    std::string name = RecordKey(record);
    if (!fields_.contains(name)) {
      fields_[name] = CountFields(record);
    }
    return name;
  }
  // How many of the field `name` a struct `record` has, 2 for more.
  int CountOf(const std::string &record, const std::string &name) const {
    auto fields = fields_.find(record);
    if (fields == fields_.end()) {
      return 0;
    }
    auto count = fields->second.find(name);
    return count == fields->second.end() ? 0 : count->second;
  }
  // Whether `record` has the struct `part` by value.
  bool IsIn(const std::string &part, const std::string &record) const {
    return CountOf(record, part) > 0;
  }
  bool HasOne(const std::string &record, std::string_view name) const {
    return CountOf(record, std::string(name)) == 1;
  }
  bool HoldsArgs(const std::string &record) const {
    auto it = types_.records().find(record);
    return it != types_.records().end() &&
           (it->second.val_mask & (1U << kEndArgsBit)) != 0;
  }

 private:
  void Drain();
  void AddExported(const VarDecl &variable);
  const FuseFunction *absl_nullable NamedBy(const Stmt *absl_nonnull s) const;
  std::vector<const FuseFunction *> LiveWith(
      const absl::flat_hash_set<const FuseFunction *> &named) const;
  static std::vector<const DeclRefExpr *> AddressesIn(const FuseFunction &f);
  using Functions = absl::flat_hash_set<const FuseFunction *>;
  Functions RootsOfVariables();
  void RootsOfFunction(const FuseFunction &f, Functions &named);
  void RunOthers(const Functions &named, const Functions &wait);
  void FindRoots();
  std::optional<EndCall> SendingCall(const FuseFunction &f);
  void RunSenders();
  bool SendsItself(const FuseFunction &f) const;

  const FuseProgram &ours_;
  const FuseProgram &outside_;
  const TrackedTypes &types_;
  const absl::btree_set<std::string> &counted_;
  int64_t finished_;
  const absl::flat_hash_set<const CallExpr *> &error_calls_;
  const UnprovedFacts &unproved_;
  bool is_steady_;
  const absl::btree_set<std::string> &set_for_others_;
  absl::btree_set<std::string> kept_clean_ = {};
  // By record, how many there are of each field.
  absl::flat_hash_map<std::string, absl::flat_hash_map<std::string, int>>
      fields_ = {};
  std::deque<EndRun> runs_ = {};
  absl::flat_hash_map<std::string, size_t> run_of_ = {};
  std::vector<size_t> work_ = {};
  absl::flat_hash_map<const FuseFunction *, std::unique_ptr<EndBody>> bodies_ =
      {};
  absl::flat_hash_map<const FuseFunction *, bool> touches_ = {};
  absl::flat_hash_set<std::string> seen_ = {};
  absl::btree_set<std::string> found_set_ = {};
  absl::flat_hash_set<const FuseFunction *> ran_ = {};
  absl::flat_hash_set<const FuseFunction *> sending_ = {};  // of RunSenders
  absl::flat_hash_set<const FuseFunction *> ends_ = {};
  absl::flat_hash_set<const clang::Decl *> roots_ = {};
  absl::flat_hash_map<const Expr *, EndValue> constants_ = {};
  EndRuns result_ = {};
};

// One function, in one state it is called in.
class Walk {
 public:
  Walk(Runner &runner, size_t id, const EndRun &run)
      : runner_(runner),
        id_(id),
        call_(run.call),
        called_by_(run.called_by),
        body_(runner.BodyOf(*run.call.f)),
        context_(run.call.f->decl->getASTContext()) {}

  absl::btree_map<std::string, EndOutcome> Outcomes();

 private:
  using States = std::vector<EndState>;

  void Refuse(const Stmt *absl_nonnull s, std::string_view why) {
    runner_.Refuse(call_.f->where, absl::StrCat(why, LocationText(s, context_)),
                   called_by_);
  }

  EndState Entry();
  void GiveByAddress(const clang::ParmVarDecl &param, const EndValue &value,
                     EndState &state);
  void Visit(const CFGBlock *absl_nullable block, EndState state);
  void RunBlock(const CFGBlock &block, EndState state);
  void Return(const clang::ReturnStmt &ret, States now);
  void Leave(const CFGBlock &block, const EndState &state);
  void Finish(EndState state, const EndValue &result);

  // The states after `s`, none where no path goes on.
  void Step(const Stmt *absl_nonnull s, EndState state, States &after);
  void StepOn(const Stmt *absl_nonnull s, EndState state, States &after);
  EndValue AskedForSteady(const Stmt *absl_nonnull s,
                          const EndState &state) const;
  void Keep(const Stmt *absl_nonnull s, EndState state, const EndValue &value,
            States &after) const;
  void GiveAssembly(const clang::AsmStmt *absl_nonnull s, EndState &state);
  void Declare(const clang::DeclStmt &declared, EndState &state);
  bool IsOfDeclaredStruct(const clang::InitListExpr &list) const;
  void DeclareStruct(const VarDecl &variable, EndState &state);
  void LoseStruct(const EndValue &value, const EndState &state);
  void InitFields(const clang::InitListExpr &list, const EndValue &object,
                  EndState &state);

  EndValue ValueOf(const Expr *absl_nonnull e, const EndState &state) const;
  // What `e`, no call, comes to; nothing where the path ends.
  std::optional<EndValue> Compute(const Expr *absl_nonnull e, EndState &state);
  EndValue CastOfNumber(EndValue value, QualType from, QualType to) const;
  std::optional<EndValue> ComputeLoad(const CastExpr &cast, EndState &state);
  std::optional<EndValue> ComputeCast(const CastExpr &cast, EndState &state);
  EndValue ComputeNumber(const CastExpr &cast, EndState &state);
  std::optional<EndValue> ComputeUnary(const UnaryOperator &u, EndState &state);
  std::optional<EndValue> ComputeBinary(const BinaryOperator &b,
                                        EndState &state);
  EndValue ComputeEither(const clang::ConditionalOperator &e, EndState &state);
  EndValue AroundLink(const ContainerOfInfo &container, const EndValue &link,
                      QualType type, EndState &state) const;
  EndValue ComputeBlock(const clang::StmtExpr &e, EndState &state);
  static EndValue Compare(const BinaryOperator &b, const EndValue &left,
                          const EndValue &right, const EndState &state);
  static EndValue Joined(const BinaryOperator &b, const EndValue &left,
                         const EndValue &right, const EndState &state);
  EndValue Moved(const BinaryOperator &b, const EndValue &pointer) const;

  EndPlace PlaceOf(const Expr *absl_nonnull e, const EndState &state) const;
  std::optional<EndValue> Assign(const BinaryOperator &b, const EndValue &right,
                                 EndState &state);
  EndPlace PlaceOfWhole(const Expr *absl_nonnull e,
                        const EndState &state) const;
  static EndPlace PlaceOfVariable(const VarDecl *absl_nonnull variable,
                                  const EndState &state);
  EndValue AddressOf(const Expr *absl_nonnull e, const EndState &state) const;
  std::optional<EndValue> Load(const EndPlace &place, QualType type,
                               EndState &state);
  EndValue LoadField(const EndPlace &place, QualType type, EndState &state);
  void AddMaybe(EndObject &object, const std::string &name,
                const EndValue &value) const;
  void SetField(EndObject &object, const std::string &name,
                const EndValue &value) const;
  void Reconsider(EndObject &object) const;
  bool GiveMaybe(const EndValue &base, const std::string &name,
                 EndState &state);
  void ForgetLinks(const EndValue &value, QualType type, EndState &state) const;
  // Others may have `value`, a pointer of `type`, from now on, and may find it
  // in a list if that is what it is the address of.
  void Give(const Stmt *absl_nonnull at, const EndValue &value, QualType type,
            EndState &state);
  EndValue FindField(const std::string &name, const EndValue &base,
                     QualType type, bool may_be_args, EndState &state);
  EndValue LoadOfTable(const EndPlace &place) const;
  bool MayHold(const EndPlace &place, const EndValue &value,
               const EndState &state) const;
  bool IsInArgs(const EndValue &value, const EndState &state) const;
  EndValue LoadFlag(const EndPlace &place, const EndState &state);
  void SetFlag(const EndPlace &place, const EndValue &value, EndState &state);
  void ForgetFlags(EndObject &object);
  bool MayWriteFlags(const EndObject &object, QualType type) const;
  void ForgetCast(const EndValue &value, QualType to, EndState &state);
  void SetSteady(const EndPlace &place, const EndValue &value, EndState &state);
  // Whether the path goes on.
  bool Store(const Expr *absl_nonnull at, const EndPlace &place,
             const EndValue &value, EndState &state);
  void StoreField(const Expr *absl_nonnull at, const EndPlace &place,
                  const EndValue &value, EndState &state);
  void StoreStruct(const Expr *absl_nonnull at, const EndValue &base,
                   QualType type, EndState &state);
  EndValue Found(QualType pointee, EndState &state) const;
  EndValue Named(const EndValue &value, QualType pointer,
                 EndState &state) const;

  // `end` is set to `value` in what `place` is in.
  void Arm(const Expr *absl_nonnull at, const EndValue &args,
           const EndValue &value, EndState &state);
  void Attach(const Expr *absl_nonnull at, const EndValue &request,
              const EndValue &args, EndState &state);
  // Gives what others may have from now on, as this.
  std::vector<EndValue> Depart(const Stmt *absl_nonnull at,
                               const EndValue &request, const EndValue &args,
                               EndState &state);
  // Nobody reads the arguments of `request` any more.
  static void Release(const EndValue &request, EndState &state);
  // Others may have `value` from now on.
  void Escape(const Stmt *absl_nonnull at, const EndValue &value,
              EndState &state) {
    EscapeAll(at, {value}, state);
  }
  // The same, where no load of it says that it may be an address in arguments.
  void Lose(const Stmt *absl_nonnull at, const EndValue &value,
            EndState &state) {
    if (IsInside(value, state)) {
      Refuse(at, "loses sight of what may be arguments");
    }
    Escape(at, value, state);
  }
  // The same, of what is put in `variable`; null where that is not known.
  void LoseIn(const Stmt *absl_nonnull at, const VarDecl *absl_nullable variable,
              const EndValue &value, EndState &state) {
    if (variable != nullptr && IsVoidPtrType(variable->getType())) {
      Escape(at, value, state);  // Load says that it may be one
    } else {
      Lose(at, value, state);
    }
  }
  void EscapeAll(const Stmt *absl_nonnull at, std::vector<EndValue> work,
                 EndState &state);
  bool HidesSlot(const CastExpr &cast, const EndValue &value,
                 const EndState &state) const;
  bool MayCopy(const EndPlace &place, QualType type, const EndState &state);
  void EscapeFields(const Stmt *absl_nonnull at, const EndValue &value,
                    EndState &state, std::vector<EndValue> &work);
  // Others may have `args` from now on, in `field` of one struct and nowhere
  // else, as IsKeptClean says; `why` is what the path does with them. Gives what
  // they may have with it.
  std::vector<EndValue> KeepClean(const Stmt *absl_nonnull at,
                                  const EndValue &args, std::string_view why,
                                  const std::string &field, EndState &state);
  // Of what others have, any may be `args`, which are not clean any more.
  static void Suspect(const EndValue &args, EndState &state);

  void Call(const CallExpr &call, EndState state, States &after);
  bool PassesOver(const CallExpr &call, const FuseFunction &callee,
                  const std::vector<EndValue> &args, EndState &state);
  void CallOurs(const CallExpr &call, const FuseFunction &callee,
                const std::vector<EndValue> &args, EndState state,
                States &after);
  void AfterCall(const CallExpr &call, const EndRun &run,
                 const EndOutcome &outcome, const std::vector<int> &given,
                 const std::vector<EndValue> &args, EndState state,
                 States &after);
  void CheckSent(const CallExpr &call, const EndRun &run,
                 const EndOutcome &outcome, const std::vector<EndValue> &args,
                 const std::vector<EndObject> &before);
  bool TakesAlone(const EndRun &run, const EndOutcome &outcome) const;
  bool IsForwarded(const EndValue &args) const;
  void CallEnd(const CallExpr &call, EndState state, States &after);
  bool OnlyReads(const CallExpr &call, const FunctionDecl &callee) const;
  void GiveAll(const CallExpr &call, const FunctionDecl &callee,
               const std::vector<EndValue> &args, EndState &state);
  void CallOther(const CallExpr &call, const FunctionDecl &callee,
                 const std::vector<EndValue> &args, EndState state,
                 States &after);
  bool CallSplits(const CallExpr &call, const FunctionDecl &callee,
                  const std::vector<EndValue> &args, const EndState &state,
                  States &after);
  bool CallOfIterator(const CallExpr &call, const FunctionDecl &callee,
                      const std::vector<EndValue> &args, const EndState &state,
                      States &after);
  bool CallOfErrors(const CallExpr &call, std::string_view name,
                    const EndValue &arg, const EndState &state, States &after);
  void AskIsError(const CallExpr &call, const EndValue &arg,
                  const EndState &state, States &after) const;
  void CallOfBit(const CallExpr &call, const BitOp &op, const EndValue &bits,
                 const EndState &state, States &after) const;
  bool IsOfFinished(const CallExpr &call) const;
  void DropReference(const CallExpr &call, const EndValue &arg,
                     const EndState &state, States &after);
  bool CallOnObject(const CallExpr &call, std::string_view name,
                    const std::vector<EndValue> &args, EndState &state);
  void Free(const CallExpr &call, const EndValue &value, EndState &state);
  void Fill(const CallExpr &call, const EndValue &value, EndState &state);
  void AddToList(const Stmt *absl_nonnull at, const EndValue &value,
                 EndState &state);
  void PutInList(const CallExpr &call, const std::vector<EndValue> &args,
                 EndState &state);
  void GiveFlags(EndObject &object);
  static void TakeFromList(const EndValue &value, std::string_view link,
                           EndState &state);

  // `state` where `condition` came to `taken`; whether it can.
  bool Narrow(const Expr *absl_nonnull condition, bool taken,
              EndState &state) const;
  void NarrowLess(const BinaryOperator &b, bool taken, EndState &state) const;
  bool NarrowPlace(const EndPlace &place, bool taken, EndState &state) const;
  bool NarrowVariable(const VarDecl *absl_nonnull variable, bool taken,
                      EndState &state) const;
  static bool NarrowValue(EndValue value, bool taken, EndState &state);

  Runner &runner_;
  size_t id_;
  const EndCall &call_;
  std::string_view called_by_;
  const EndBody &body_;
  const ASTContext &context_;
  std::vector<std::pair<const CFGBlock *, EndState>> work_ = {};
  absl::flat_hash_set<std::string> seen_ = {};
  absl::btree_map<std::string, EndOutcome> outcomes_ = {};
  bool too_many_ = false;
};

// ---- The paths of a function ----

// What `value` leads to, which who has `value` has too; this path forgets it.
std::vector<EndValue> TakeFields(const EndValue &value, EndState &state) {
  std::vector<EndValue> taken;
  for (const auto &[name, field] : std::exchange(state.At(value).fields, {})) {
    if (field.object != value.object) {
      taken.push_back(field);
    }
  }
  state.At(value).zeroed = false;
  return taken;
}

// `param`, whose address is taken, has `value`. What it is when it is read,
// Load says: it may be set by its address.
void Walk::GiveByAddress(const clang::ParmVarDecl &param, const EndValue &value,
                         EndState &state) {
  const Stmt *at = call_.f->decl->getBody();
  if (!IsVoidPtrType(param.getType())) {
    Lose(at, value, state);
    return;
  }
  // Load says that it may be one in arguments, and end_gate.cc lets nobody
  // make arguments of a `void *`.
  if (!value.Is(Kind::kObject) || IsInArgs(value, state)) {
    return;
  }
  // What is in it may be written by what Load finds, which is not known to be
  // it; nobody has it for longer.
  EscapeAll(at, TakeFields(value, state), state);
  state.At(value).flags_known = false;
  state.At(value).fresh = false;
}

EndState Walk::Entry() {
  EndState state{.heap = call_.heap};
  for (unsigned i = 0; i < call_.f->decl->getNumParams(); ++i) {
    const clang::ParmVarDecl *param = call_.f->decl->getParamDecl(i);
    EndValue value = i < call_.args.size() ? call_.args[i] : EndValue{};
    if (IsStruct(param->getType())) {
      value = state.Add({.record = runner_.RecordNameOf(param->getType())});
    }
    value = Named(value, param->getType(), state);
    if (body_.addressed.contains(param)) {
      GiveByAddress(*param, value, state);
      continue;
    }
    state.variables[param] = value;
  }
  return state;
}

absl::btree_map<std::string, EndOutcome> Walk::Outcomes() {
  Visit(&body_.path->cfg->getEntry(), Entry());
  while (!work_.empty() && !too_many_) {
    auto [block, state] = std::move(work_.back());
    work_.pop_back();
    RunBlock(*block, std::move(state));
  }
  return std::move(outcomes_);
}

void Walk::Visit(const CFGBlock *absl_nullable block, EndState state) {
  if (block == nullptr) {
    return;
  }
  const auto &live = body_.path->live.at(block);
  for (auto it = state.variables.begin(); it != state.variables.end();) {
    bool is_used = !it->second.Is(Kind::kUnknown) &&
                   (IsStruct(it->first->getType()) ||
                    live.contains(it->first));
    it = is_used ? std::next(it) : state.variables.erase(it);
  }
  auto operands = body_.live_operands.find(block);
  for (auto it = state.operands.begin(); it != state.operands.end();) {
    bool is_used = operands != body_.live_operands.end() &&
                   operands->second.contains(it->first);
    it = is_used ? std::next(it) : state.operands.erase(it);
  }
  WithoutGarbage(state, call_.heap.size());
  if (!seen_.insert(absl::StrCat(block->getBlockID(), " ", KeyOf(state)))
           .second) {
    return;
  }
  if (seen_.size() > kMostStates) {
    runner_.Refuse(call_.f->where, "it has too many states to follow",
                   called_by_);
    too_many_ = true;
    return;
  }
  work_.emplace_back(block, std::move(state));
}

void Walk::RunBlock(const CFGBlock &block, EndState state) {
  States now = {std::move(state)};
  for (const Stmt *s : StatementsIn(block)) {
    if (const auto *ret = llvm::dyn_cast<clang::ReturnStmt>(s)) {
      Return(*ret, std::move(now));
      return;
    }
    States next;
    for (EndState &each : now) {
      Step(s, std::move(each), next);
    }
    now = std::move(next);
  }
  if (block.hasNoReturnElement()) {
    return;  // the CFG goes on to the exit, and the path does not
  }
  bool is_end = &block == &body_.path->cfg->getExit();
  for (EndState &each : now) {
    if (is_end) {
      Finish(std::move(each), {});
    } else {
      Leave(block, each);
    }
  }
}

void Walk::Return(const clang::ReturnStmt &ret, States now) {
  for (EndState &each : now) {
    EndValue result = ret.getRetValue() == nullptr
                          ? EndValue{}
                          : ValueOf(ret.getRetValue(), each);
    Finish(std::move(each), result);
  }
}

void Walk::Leave(const CFGBlock &block, const EndState &state) {
  const Stmt *terminator = block.getTerminatorStmt();
  const auto *condition =
      llvm::dyn_cast_or_null<Expr>(block.getLastCondition());
  if (condition == nullptr || block.succ_size() != 2 ||
      llvm::isa<clang::SwitchStmt>(terminator)) {
    for (const CFGBlock::AdjacentBlock &next : block.succs()) {
      Visit(next.getReachableBlock(), state);
    }
    return;
  }
  condition = condition->IgnoreParens();
  bool taken = true;
  for (const CFGBlock::AdjacentBlock &next : block.succs()) {
    EndState edge = state;
    if (Narrow(condition, taken, edge)) {
      // The value is kept for a `&&`, a `||` or a `?:` that it is in.
      if (llvm::isa<Expr>(ParentPast(condition, body_.parent))) {
        edge.operands[condition] = Number(taken);
      } else {
        edge.operands.erase(condition);
      }
      Visit(next.getReachableBlock(), std::move(edge));
    }
    taken = false;
  }
}

// Whether a request points to the arguments in `value`.
bool IsOfRequest(const EndValue &value, const EndState &state) {
  const EndObject &object = state.heap[static_cast<size_t>(value.object)];
  return object.attached || object.kept || object.held ||
         absl::c_any_of(state.heap, [&](const EndObject &request) {
           return request.sent.Is(Kind::kObject) &&
                  request.sent.object == value.object;
         });
}

// A struct of the stack is gone, as one that is freed: no request may have it.
void Walk::LoseStruct(const EndValue &value, const EndState &state) {
  const EndObject &object = state.heap[static_cast<size_t>(value.object)];
  if (IsOfRequest(value, state) || object.lost ||
      object.flight == Flight::kFlight) {
    runner_.Refuse(call_.f->where,
                   "loses arguments of its stack that a request points to",
                   called_by_);
  }
}

void Walk::Finish(EndState state, const EndValue &result) {
  for (const auto &[variable, value] : state.variables) {
    if (IsStruct(variable->getType())) {
      LoseStruct(value, state);
    }
  }
  state.variables.clear();
  state.operands.clear();
  // The result is the only name that is left.
  state.variables[nullptr] = result;
  // Its caller may be one that is not read.
  EndState given = state;
  Escape(call_.f->decl->getBody(), result, given);
  WithoutGarbage(state, call_.heap.size());
  EndOutcome outcome{.result = Plain(state.variables[nullptr]),
                     .heap = std::move(state.heap)};
  std::string key = absl::StrCat(KeyOf(outcome.result), KeyOf(outcome.heap));
  outcomes_.emplace(std::move(key), std::move(outcome));
}

// ---- Conditions ----

bool Walk::NarrowValue(EndValue value, bool taken, EndState &state) {
  std::optional<bool> truth = TruthOf(value, state);
  if (truth.has_value()) {
    return *truth == taken;
  }
  if (!value.Is(Kind::kObject)) {
    return true;
  }
  if (taken) {
    state.At(value).maybe_null = false;
    return true;
  }
  Replace(value, {.kind = Kind::kNull}, state);
  return true;
}

bool Walk::NarrowPlace(const EndPlace &place, bool taken,
                       EndState &state) const {
  if (const VarDecl *variable = place.variable; variable != nullptr) {
    return NarrowVariable(variable, taken, state);
  }
  if (place.kind != EndPlace::Kind::kField || !place.base.Is(Kind::kObject)) {
    return true;
  }
  const EndObject &object = state.At(place.base);
  auto it = object.fields.find(place.FieldName());
  if (it != object.fields.end()) {
    NarrowValue(it->second, taken, state);
  }
  return true;
}

bool Walk::NarrowVariable(const VarDecl *absl_nonnull variable, bool taken,
                          EndState &state) const {
  auto it = state.variables.find(variable);
  if (it != state.variables.end() && IsNatural(it->second)) {
    if (!taken) {
      it->second = Number(false);
    }
    return true;
  }
  if (it != state.variables.end() && !it->second.Is(Kind::kUnknown)) {
    return NarrowValue(it->second, taken, state);
  }
  if (!variable->hasLocalStorage() || body_.addressed.contains(variable)) {
    return true;
  }
  if (IsScalarNumber(variable->getType())) {
    state.variables[variable] = Number(taken);
  } else if (!taken) {
    state.variables[variable] = {.kind = Kind::kNull};
  }
  return true;
}

// Whether what `cast` makes is other than 0 just where its operand is.
bool KeepsTruth(const CastExpr &cast, const ASTContext &context) {
  switch (cast.getCastKind()) {
    case clang::CK_IntegralToBoolean:
    case clang::CK_PointerToBoolean:
    case clang::CK_NoOp:
    case clang::CK_BitCast:
      return true;
    case clang::CK_IntegralCast:
      return SizeOf(cast.getType(), context) >=
             SizeOf(cast.getSubExpr()->getType(), context);
    default:
      return false;
  }
}

// A condition, and what it came to.
struct Asked {
  const Expr *absl_nonnull condition;
  bool taken;
};

// What `asked` says of a part of its condition; nothing where there is none.
std::optional<Asked> InsideOf(const Asked &asked, const ASTContext &context) {
  const Expr *condition = asked.condition;
  if (const auto *u = llvm::dyn_cast<UnaryOperator>(condition);
      u != nullptr && u->getOpcode() == clang::UO_LNot) {
    return Asked{.condition = u->getSubExpr(), .taken = !asked.taken};
  }
  if (const auto *b = llvm::dyn_cast<BinaryOperator>(condition);
      b != nullptr && b->isEqualityOp()) {
    bool is_zero = (b->getOpcode() == clang::BO_EQ) == asked.taken;
    if (IsNullExpr(b->getRHS(), context)) {
      return Asked{.condition = b->getLHS(), .taken = !is_zero};
    }
    if (IsNullExpr(b->getLHS(), context)) {
      return Asked{.condition = b->getRHS(), .taken = !is_zero};
    }
    return std::nullopt;
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(condition)) {
    const FunctionDecl *callee = call->getDirectCallee();
    if (callee != nullptr && NameOf(callee) == "__builtin_expect") {
      return Asked{.condition = call->getArg(0), .taken = asked.taken};
    }
    return std::nullopt;
  }
  if (const auto *cast = llvm::dyn_cast<CastExpr>(condition);
      cast != nullptr && KeepsTruth(*cast, context)) {
    return Asked{.condition = cast->getSubExpr(), .taken = asked.taken};
  }
  return std::nullopt;
}

// The local that `e` loads; null for anything else.
const VarDecl *absl_nullable LoadedLocal(const Expr *absl_nonnull e) {
  const auto *cast = llvm::dyn_cast<CastExpr>(e->IgnoreParens());
  const VarDecl *variable =
      cast == nullptr || cast->getCastKind() != clang::CK_LValueToRValue
          ? nullptr
          : NamedVariable(cast->getSubExpr());
  return variable != nullptr && variable->hasLocalStorage() ? variable
                                                            : nullptr;
}

// `b` is `x < y` of two unsigned locals, as in the kernel's min(), and is
// `taken`: where the greater one is not negative, the other is not either.
void Walk::NarrowLess(const BinaryOperator &b, bool taken,
                      EndState &state) const {
  const VarDecl *less = LoadedLocal(taken ? b.getLHS() : b.getRHS());
  const VarDecl *than = LoadedLocal(taken ? b.getRHS() : b.getLHS());
  if (less == nullptr || than == nullptr ||
      !IsSizeType(less->getType(), context_) ||
      body_.addressed.contains(less)) {
    return;
  }
  auto known = state.variables.find(than);
  if (known != state.variables.end() && IsNatural(known->second) &&
      !IsNatural(state.variables[less])) {
    state.variables[less] = {.kind = Kind::kNatural};
  }
}

bool Walk::Narrow(const Expr *absl_nonnull condition, bool taken,
                  EndState &state) const {
  if (const auto *b = llvm::dyn_cast<BinaryOperator>(condition->IgnoreParens());
      b != nullptr && b->getOpcode() == clang::BO_LT) {
    NarrowLess(*b, taken, state);
  }
  std::optional<Asked> asked = Asked{.condition = condition, .taken = taken};
  while (asked.has_value()) {
    asked->condition = asked->condition->IgnoreParens();
    std::optional<bool> known = TruthOf(ValueOf(asked->condition, state), state);
    if (known.has_value() && *known != asked->taken) {
      return false;
    }
    if (const auto *cast = llvm::dyn_cast<CastExpr>(asked->condition);
        cast != nullptr && cast->getCastKind() == clang::CK_LValueToRValue) {
      return NarrowPlace(PlaceOf(cast->getSubExpr(), state), asked->taken,
                         state);
    }
    asked = InsideOf(*asked, context_);
  }
  return true;
}

// ---- Statements ----

// Whether `e` has a place and no value of its own.
bool IsPlace(const Expr *absl_nonnull e) { return e->isGLValue(); }

void Walk::Keep(const Stmt *absl_nonnull s, EndState state,
                const EndValue &value, States &after) const {
  // The operands of `s` are used now.
  for (auto it = state.operands.begin(); it != state.operands.end();) {
    const Stmt *up = it->first;
    while (up != nullptr && up != s) {
      auto parent = body_.parent.find(up);
      up = parent == body_.parent.end() ? nullptr : parent->second;
    }
    it = up == s ? state.operands.erase(it) : std::next(it);
  }
  const auto *e = llvm::dyn_cast<Expr>(s);
  if (e != nullptr && !value.Is(Kind::kUnknown) &&
      body_.path->used.contains(e)) {
    state.operands[e] = value;
  }
  after.push_back(std::move(state));
}

// The object whose kSteadyField `s` loads, if `state` does not know it.
EndValue Walk::AskedForSteady(const Stmt *absl_nonnull s,
                              const EndState &state) const {
  const auto *cast = llvm::dyn_cast<CastExpr>(s);
  if (cast == nullptr || cast->getCastKind() != clang::CK_LValueToRValue) {
    return {};
  }
  EndPlace place = PlaceOf(cast->getSubExpr(), state);
  bool is_asked =
      place.kind == EndPlace::Kind::kField && place.base.Is(Kind::kObject) &&
      runner_.IsSteady(place.FieldName()) &&
      !state.heap[static_cast<size_t>(place.base.object)].steady.has_value();
  return is_asked ? place.base : EndValue{};
}

void Walk::Step(const Stmt *absl_nonnull s, EndState state, States &after) {
  if (EndValue asked = AskedForSteady(s, state); asked.Is(Kind::kObject)) {
    EndState other = state;
    state.At(asked).steady = true;
    other.At(asked).steady = false;
    StepOn(s, std::move(other), after);
  }
  StepOn(s, std::move(state), after);
}

void Walk::StepOn(const Stmt *absl_nonnull s, EndState state, States &after) {
  if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
    Call(*call, std::move(state), after);
    return;
  }
  if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(s)) {
    Declare(*declared, state);
    Keep(s, std::move(state), {}, after);
    return;
  }
  const auto *e = llvm::dyn_cast<Expr>(s);
  if (e == nullptr) {
    GiveAssembly(llvm::cast<clang::AsmStmt>(s), state);
    Keep(s, std::move(state), {}, after);
    return;
  }
  if (IsPlace(e)) {
    // Its operands are still those of who loads it, or stores in it.
    after.push_back(std::move(state));
    return;
  }
  if (const auto *list = llvm::dyn_cast<clang::InitListExpr>(e)) {
    if (IsOfDeclaredStruct(*list)) {
      // Its operands are still those of DeclareStruct.
      after.push_back(std::move(state));
      return;
    }
    for (const Expr *each : list->inits()) {
      Lose(e, ValueOf(each, state), state);
    }
  }
  if (std::optional<EndValue> value = Compute(e, state)) {
    Keep(s, std::move(state), *value, after);
  }
}

void Walk::GiveAssembly(const clang::AsmStmt *absl_nonnull s, EndState &state) {
  for (const Stmt *child : s->children()) {
    const auto *e = llvm::cast<Expr>(child);
    Lose(s, IsPlace(e) ? AddressOf(e, state) : ValueOf(e, state), state);
    if (EndPlace place = PlaceOf(e, state);
        place.kind == EndPlace::Kind::kVariable) {
      state.variables.erase(place.variable);
    }
  }
}

// Whether `list` is, or is in, what a local struct is declared with.
bool Walk::IsOfDeclaredStruct(const clang::InitListExpr &list) const {
  for (const Stmt *in = &list;;) {
    const Stmt *up = body_.parent.at(in);
    if (const auto *declared = llvm::dyn_cast<clang::DeclStmt>(up)) {
      return absl::c_any_of(declared->decls(), [&](const clang::Decl *absl_nonnull d) {
        const auto *variable = llvm::dyn_cast<VarDecl>(d);
        return variable != nullptr && variable->hasLocalStorage() &&
               IsStruct(variable->getType()) &&
               variable->getInit() != nullptr &&
               variable->getInit()->IgnoreParenImpCasts() == in;
      });
    }
    if (!llvm::isa<clang::InitListExpr, clang::DesignatedInitExpr>(up)) {
      return false;
    }
    in = up;
  }
}

void Walk::Declare(const clang::DeclStmt &declared, EndState &state) {
  for (const clang::Decl *d : declared.decls()) {
    const auto *variable = llvm::cast<VarDecl>(d);  // as in UsersIn
    const Expr *init = variable->getInit();
    if (IsStruct(variable->getType())) {
      DeclareStruct(*variable, state);
      continue;
    }
    if (init == nullptr || !variable->hasLocalStorage()) {
      ForgetVariable(*variable, state);
      state.variables.erase(variable);
      continue;
    }
    if (body_.addressed.contains(variable) &&
        IsSizeType(variable->getType(), context_)) {
      EndValue cell = state.Add({.end_set = false,
                                 .flight = Flight::kHome,
                                 .cell = true,
                                 .fresh = true,
                                 .others = false});
      StoreCell(cell.object, ValueOf(init, state), state);
      state.variables[variable] = cell;
      continue;
    }
    Store(init, {.kind = EndPlace::Kind::kVariable, .variable = variable},
          ValueOf(init, state), state);
  }
}

void Walk::DeclareStruct(const VarDecl &variable, EndState &state) {
  if (!variable.hasLocalStorage()) {
    return;
  }
  const auto *list =
      variable.getInit() == nullptr
          ? nullptr
          : llvm::dyn_cast<clang::InitListExpr>(
                variable.getInit()->IgnoreParenImpCasts());
  // That of the last time round a loop.
  if (auto last = state.variables.find(&variable);
      last != state.variables.end()) {
    LoseStruct(last->second, state);
  }
  EndValue object = state.Add(
      {.record = runner_.RecordNameOf(variable.getType()),
       .end_set = list == nullptr,
       .flight = Flight::kHome,
       .flags_known = list != nullptr,
       .fresh = true,
       .others = false,
       .zeroed = list != nullptr});
  state.variables[&variable] = object;
  if (list != nullptr) {
    InitFields(*list, object, state);
  }
}

void Walk::InitFields(const clang::InitListExpr &list, const EndValue &object,
                      EndState &state) {
  std::vector<const clang::InitListExpr *> work = {&list};
  while (!work.empty()) {
    const clang::InitListExpr *each = work.back();
    work.pop_back();
    if (!IsStruct(each->getType())) {
      // An array: which element has what is not known.
      for (const Expr *e : each->inits()) {
        Lose(e, ValueOf(e, state), state);
      }
      continue;
    }
    for (const auto &[name, value] : FieldsOf(each)) {
      const Expr *e = value->IgnoreParens();
      if (const auto *inner = llvm::dyn_cast<clang::InitListExpr>(e)) {
        work.push_back(inner);
      } else if (!llvm::isa<clang::ImplicitValueInitExpr>(e)) {
        const clang::FieldDecl *field = ABSL_DIE_IF_NULL(
            FieldNamed(RecordOf(each->getType()), name));
        StoreField(
            e, {.kind = EndPlace::Kind::kField, .base = object, .field = field},
            ValueOf(e, state), state);
      }
    }
  }
}

// ---- Expressions ----

EndValue Walk::ValueOf(const Expr *absl_nonnull e,
                       const EndState &state) const {
  e = e->IgnoreParens();
  auto it = state.operands.find(e);
  return it != state.operands.end() ? it->second
                                    : runner_.ConstantValue(e, context_);
}

// Whether this path made a value of `e` that is known and not used yet.
bool HasValue(const Expr *absl_nonnull e, const EndState &state) {
  return state.operands.contains(e->IgnoreParens());
}

std::optional<EndValue> Walk::Compute(const Expr *absl_nonnull e,
                                      EndState &state) {
  if (EndValue constant = runner_.ConstantValue(e, context_);
      !constant.Is(Kind::kUnknown)) {
    return constant;
  }
  if (const auto *cast = llvm::dyn_cast<CastExpr>(e)) {
    return ComputeCast(*cast, state);
  }
  if (const auto *u = llvm::dyn_cast<UnaryOperator>(e)) {
    return ComputeUnary(*u, state);
  }
  if (const auto *b = llvm::dyn_cast<BinaryOperator>(e)) {
    return ComputeBinary(*b, state);
  }
  if (const auto *either = llvm::dyn_cast<clang::ConditionalOperator>(e)) {
    return ComputeEither(*either, state);
  }
  if (const auto *block = llvm::dyn_cast<clang::StmtExpr>(e)) {
    return ComputeBlock(*block, state);
  }
  if (llvm::isa<clang::UnaryExprOrTypeTraitExpr, clang::InitListExpr,
                clang::DesignatedInitExpr, clang::ImplicitValueInitExpr>(e)) {
    return EndValue{};  // the first runs nothing; Declare reads the others
  }
  for (const Stmt *child : e->children()) {
    Lose(e, ValueOf(llvm::cast<Expr>(child), state), state);
  }
  return EndValue{};
}

// A struct that `value`, unknown, points to by its type.
EndValue Walk::Found(QualType pointee, EndState &state) const {
  std::string record = runner_.RecordNameOf(pointee);
  bool stale = absl::c_any_of(state.heap, [&](const EndObject &o) {
    return o.last_reference && o.record == record;
  });
  return state.Add(
      {.record = std::move(record), .stale = stale, .maybe_null = true,
       .maybe_error = true});
}

// `value` as one of the type `pointer`.
EndValue Walk::Named(const EndValue &value, QualType pointer,
                     EndState &state) const {
  if (!pointer->isPointerType() ||
      !runner_.IsFollowed(pointer->getPointeeType()) ||
      pointer->getPointeeType()->isPointerType()) {
    return value;
  }
  if (value.Is(Kind::kUnknown)) {
    return Found(pointer->getPointeeType(), state);
  }
  if (value.Is(Kind::kObject)) {
    std::string record = runner_.RecordNameOf(pointer->getPointeeType());
    EndObject &object = state.At(value);
    if (object.record.empty() || runner_.IsIn(object.record, record)) {
      object.record = record;
      Reconsider(object);
    }
  }
  return value;
}

// `value`, a number of the type `from`, as one of the type `to`.
EndValue Walk::CastOfNumber(EndValue value, QualType from, QualType to) const {
  value = AsNumber(value, from, to, context_);
  if (value.is_int &&
      SizeOf(to, context_) >= SizeOf(context_.IntTy, context_)) {
    return value;
  }
  bool may_lose = SizeOf(to, context_) < SizeOf(from, context_);
  return value.Is(Kind::kNonZero) && may_lose ? EndValue{} : value;
}

// The address in `cast` becomes a number.
EndValue Walk::ComputeNumber(const CastExpr &cast, EndState &state) {
  EndValue value = ValueOf(cast.getSubExpr(), state);
  // A number that is only compared gives the address to nobody.
  if (const auto *asked =
          llvm::dyn_cast<BinaryOperator>(ParentPast(&cast, body_.parent));
      asked != nullptr && asked->isComparisonOp()) {
    return FromTruth(TruthOf(value, state));
  }
  // Nor does one that says of a node, in that node, that it is in no tree.
  if (const auto *cleared =
          llvm::dyn_cast<BinaryOperator>(ParentPast(&cast, body_.parent));
      cleared != nullptr &&
      MatchRbNodeSelfOp(cleared, context_, body_.parent) != nullptr) {
    return EndValue{};
  }
  Lose(&cast, value, state);
  return EndValue{};
}

std::optional<EndValue> Walk::ComputeLoad(const CastExpr &cast,
                                          EndState &state) {
  const Expr *sub = cast.getSubExpr();
  EndPlace place = PlaceOf(sub, state);
  if (IsStruct(cast.getType())) {
    if (!MayCopy(place, cast.getType(), state)) {
      Refuse(&cast, "copies what may be an address in arguments");
    }
    Escape(&cast, AddressOf(sub, state), state);  // a copy
    return EndValue{};
  }
  return Load(place, cast.getType(), state);
}

// Whether `type` is a struct that has one of kSlots in it.
bool HasSlot(QualType type) {
  const clang::RecordDecl *record = type->getAsRecordDecl();
  const clang::RecordDecl *whole =
      record == nullptr ? nullptr : record->getDefinition();
  return whole != nullptr &&
         absl::c_any_of(CountFields(whole), [](const auto &each) {
           return IsSlot(each.first.substr(0, each.first.find('.')));
         });
}

// Whether `cast` makes of a pointer to a `void *` one to something else, by
// which what the `void *` is would be read or written unseen.
bool HidesVoid(const CastExpr &cast) {
  QualType from = cast.getSubExpr()->getType();
  QualType to = cast.getType();
  return from->isPointerType() && to->isPointerType() &&
         IsVoidPtrType(from->getPointeeType()) &&
         !IsVoidPtrType(to->getPointeeType());
}

// The same of a pointer to one of kSlots, which is `value`. What makes one to
// arguments something else, end_gate.cc says.
bool Walk::HidesSlot(const CastExpr &cast, const EndValue &value,
                     const EndState &state) const {
  QualType from = cast.getSubExpr()->getType();
  QualType to = cast.getType();
  // No cast of ComputeCast makes another thing of a pointer.
  if (!from->isPointerType() || LeadsToSlot(to) || value.Is(Kind::kNull)) {
    return false;
  }
  bool is_known = value.Is(Kind::kObject);
  bool is_slot =
      is_known ? IsSlot(state.heap[static_cast<size_t>(value.object)].record)
               : HasSlot(from->getPointeeType()) &&
                     !runner_.types().IsNonCbTracked(from);
  // The object says what a `void *` to it is.
  return is_slot && !(is_known && IsVoidPtrType(to)) &&
         !IsSameType(from->getPointeeType(), to->getPointeeType());
}

std::optional<EndValue> Walk::ComputeCast(const CastExpr &cast,
                                          EndState &state) {
  const Expr *sub = cast.getSubExpr();
  switch (cast.getCastKind()) {
    case clang::CK_LValueToRValue:
      return ComputeLoad(cast, state);
    case clang::CK_ArrayToPointerDecay:
    case clang::CK_FunctionToPointerDecay:
      return AddressOf(sub, state);
    case clang::CK_BitCast:
    case clang::CK_NoOp: {
      EndValue value = ValueOf(sub, state);
      if (std::optional<ContainerOfInfo> container =
              CanonicalDirectContainerOf(&cast, context_)) {
        return AroundLink(*container, value, cast.getType(), state);
      }
      if (HidesVoid(cast) || HidesSlot(cast, value, state)) {
        Refuse(&cast, "looks at what may be arguments as another type");
      }
      if (const clang::FieldDecl *part = PartOf(value);
          part != nullptr && !IsVoidPtrType(cast.getType()) &&
          !IsSameType(part->getType(), cast.getType()->getPointeeType())) {
        value = Whole(value);
      }
      if (!IsSameType(sub->getType(), cast.getType())) {
        ForgetCast(value, cast.getType(), state);
      }
      return Named(value, cast.getType(), state);
    }
    case clang::CK_IntegralToBoolean:
    case clang::CK_PointerToBoolean:
      return FromTruth(TruthOf(ValueOf(sub, state), state));
    case clang::CK_IntegralCast:
      return CastOfNumber(ValueOf(sub, state), sub->getType(), cast.getType());
    case clang::CK_ToVoid:
      return EndValue{};
    case clang::CK_PointerToIntegral:
      return ComputeNumber(cast, state);
    default:
      Lose(&cast, ValueOf(sub, state), state);
      return Named({}, cast.getType(), state);
  }
}

EndValue Opposite(std::optional<bool> truth) {
  return truth.has_value() ? Number(!*truth) : EndValue{};
}

std::optional<EndValue> Walk::ComputeUnary(const UnaryOperator &u,
                                           EndState &state) {
  EndValue value = ValueOf(u.getSubExpr(), state);
  switch (u.getOpcode()) {
    case clang::UO_AddrOf:
      return AddressOf(u.getSubExpr(), state);
    case clang::UO_LNot:
      return Opposite(TruthOf(value, state));
    case clang::UO_Plus:
      return value;
    case clang::UO_Minus:
      return FromTruth(TruthOf(value, state));
    case clang::UO_PreInc:
    case clang::UO_PreDec:
    case clang::UO_PostInc:
    case clang::UO_PostDec: {
      EndPlace place = PlaceOf(u.getSubExpr(), state);
      std::optional<EndValue> before =
          Load(place, u.getSubExpr()->getType(), state);
      if (!before.has_value()) {
        return std::nullopt;
      }
      if (IsInside(*before, state)) {
        return before;  // still in them, as what the place has
      }
      Store(&u, place, {}, state);
      Escape(&u, *before, state);
      return Named({}, u.getType(), state);
    }
    default:
      return EndValue{};
  }
}

EndValue Walk::Compare(const BinaryOperator &b, const EndValue &left,
                       const EndValue &right, const EndState &state) {
  if (b.isRelationalOp()) {
    return FromTruth(Ordered(b.getOpcode(), left, right));
  }
  std::optional<bool> one = TruthOf(left, state);
  std::optional<bool> other = TruthOf(right, state);
  if (!one.has_value() || !other.has_value() ||
      (*one && *other)) {
    return {};
  }
  return Number((b.getOpcode() == clang::BO_EQ) == (*one == *other));
}

// What a `&&` or a `||` comes to.
EndValue Walk::Joined(const BinaryOperator &b, const EndValue &left,
                      const EndValue &right, const EndState &state) {
  std::optional<bool> one = TruthOf(left, state);
  bool decides = b.getOpcode() == clang::BO_LOr;
  if (one == decides) {
    return Number(decides);
  }
  return one.has_value() ? FromTruth(TruthOf(right, state)) : EndValue{};
}

// `pointer` with something added or taken away: the object again where that is
// a container_of, else nothing that is known.
EndValue Walk::Moved(const BinaryOperator &b, const EndValue &pointer) const {
  for (const Stmt *up = &b;;) {
    up = body_.parent.at(up);
    if (!llvm::isa<CastExpr, clang::ParenExpr>(up)) {
      return {};
    }
    if (const auto *cast = llvm::dyn_cast<CastExpr>(up);
        cast != nullptr &&
        CanonicalDirectContainerOf(cast, context_).has_value()) {
      return Whole(pointer);
    }
  }
}

// What `b` sets its left side to. To add to a local what is at most the rest of
// a cell beyond it makes it no more than the cell.
EndValue Assigned(const BinaryOperator &b, const EndValue &right,
                  EndState &state) {
  if (!b.isCompoundAssignmentOp()) {
    return right;
  }
  auto sum = state.variables.find(NamedVariable(b.getLHS()));
  if (b.getOpcode() != clang::BO_AddAssign || sum == state.variables.end()) {
    return {};
  }
  EndValue value = Added(sum->second, right);
  ForgetTaken(state);
  return value;
}

std::optional<EndValue> Walk::Assign(const BinaryOperator &b,
                                     const EndValue &right, EndState &state) {
  EndPlace place = PlaceOf(b.getLHS(), state);
  if (b.isCompoundAssignmentOp() && b.getType()->isPointerType()) {
    std::optional<EndValue> before = Load(place, b.getType(), state);
    if (!before.has_value() || IsInside(*before, state)) {
      return before;  // still in them, as what the place has
    }
  }
  EndValue value = Assigned(b, right, state);
  if (!Store(&b, place, value, state)) {
    return std::nullopt;
  }
  return value;
}

std::optional<EndValue> Walk::ComputeBinary(const BinaryOperator &b,
                                            EndState &state) {
  EndValue right = ValueOf(b.getRHS(), state);
  if (b.isAssignmentOp()) {
    return Assign(b, right, state);
  }
  if (b.getOpcode() == clang::BO_Comma) {
    return right;
  }
  EndValue left = ValueOf(b.getLHS(), state);
  if (b.isLogicalOp()) {
    return Joined(b, left, right, state);
  }
  if (b.isComparisonOp()) {
    return Compare(b, left, right, state);
  }
  if (b.getType()->isPointerType()) {
    EndValue from = b.getLHS()->getType()->isPointerType() ? left : right;
    return IsInside(from, state) ? from : Moved(b, from);
  }
  if (b.getOpcode() == clang::BO_Or &&
      (left.Is(Kind::kNonZero) || right.Is(Kind::kNonZero))) {
    return Number(true);
  }
  return EndValue{};
}

EndValue Walk::ComputeEither(const clang::ConditionalOperator &e,
                             EndState &state) {
  const Expr *yes = e.getTrueExpr();
  const Expr *no = e.getFalseExpr();
  std::optional<bool> truth = TruthOf(ValueOf(e.getCond(), state), state);
  // Clang's CFG never makes the value of a condition with a `&&`, but this path
  // has a value of the side that it ran alone.
  if (bool has = HasValue(yes, state);
      !truth.has_value() && has != HasValue(no, state)) {
    truth = has;
  }
  if (!truth.has_value()) {
    Lose(&e, ValueOf(yes, state), state);
    Lose(&e, ValueOf(no, state), state);
    return {};
  }
  return ValueOf(*truth ? yes : no, state);
}

// What `container` is the address of, of the type `type`, where `link` is what
// it is given.
EndValue Walk::AroundLink(const ContainerOfInfo &container,
                          const EndValue &link, QualType type,
                          EndState &state) const {
  if (!link.Is(Kind::kUnknown)) {
    return Named(Whole(link), type, state);
  }
  EndValue found = Named({}, type, state);
  QualType of = container.src_ptr->getType()->getPointeeType();
  if (found.Is(Kind::kObject) &&
      (IsRecord(of, "list_head") || IsRecord(of, "rb_node"))) {
    // Whoever puts arguments in a list has not sent them (AddToList).
    state.At(found).listed = LinkIn(container.outer, container.offset);
    state.At(found).flight = Flight::kHome;
    state.At(found).maybe_null = false;
    state.At(found).maybe_error = false;
  }
  return found;
}

EndValue Walk::ComputeBlock(const clang::StmtExpr &e, EndState &state) {
  if (std::optional<ContainerOfInfo> container =
          CanonicalContainerOf(&e, context_)) {
    // The `__mptr` that it starts with. Since 7.3 it has none, and the cast that
    // it ends with is an AroundLink of its own.
    const VarDecl *source = NamedVariable(container->base);
    if (source != nullptr) {
      return AroundLink(*container, state.variables[source], e.getType(),
                        state);
    }
  }
  const Expr *last = LastOf(&e);
  return last == nullptr ? EndValue{} : ValueOf(last, state);
}

// ---- Places ----

EndPlace Walk::PlaceOf(const Expr *absl_nonnull e,
                       const EndState &state) const {
  e = e->IgnoreParens();
  const auto *member = llvm::dyn_cast<MemberExpr>(e);
  if (member == nullptr) {
    return PlaceOfWhole(e, state);
  }
  // A struct in a struct is the same object.
  const clang::FieldDecl *field = FieldOf(member);
  while (!member->isArrow()) {
    const Expr *in = member->getBase()->IgnoreParens();
    member = llvm::dyn_cast<MemberExpr>(in);
    if (member == nullptr) {
      return {.kind = EndPlace::Kind::kField,
              .base = PlaceOfWhole(in, state).base,
              .field = field};
    }
  }
  return {.kind = EndPlace::Kind::kField,
          .base = Whole(ValueOf(member->getBase(), state)),
          .field = field};
}

// The `void *` field that `*of` is, as READ_ONCE and WRITE_ONCE name it by its
// address; else null.
const clang::FieldDecl *absl_nullable FieldAtOnce(const Expr *absl_nonnull of) {
  const Expr *addressed = AddressedBy(of->IgnoreParenCasts());
  const auto *member =
      addressed == nullptr
          ? nullptr
          : llvm::dyn_cast<MemberExpr>(addressed->IgnoreParens());
  return member != nullptr && IsVoidPtrType(member->getType())
             ? FieldOf(member)  // ComputeCast lets it be no other type
             : nullptr;
}

// Of `e`, which is no member of a struct.
EndPlace Walk::PlaceOfWhole(const Expr *absl_nonnull e,
                            const EndState &state) const {
  if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(e)) {
    const auto *variable = llvm::dyn_cast<VarDecl>(ref->getDecl());
    return variable == nullptr ? EndPlace{} : PlaceOfVariable(variable, state);
  }
  if (const auto *u = llvm::dyn_cast<UnaryOperator>(e);
      u != nullptr && u->getOpcode() == clang::UO_Deref) {
    EndValue to = ValueOf(u->getSubExpr(), state);
    if (to.Is(Kind::kObject) &&
        state.heap[static_cast<size_t>(to.object)].cell &&
        IsSizeType(e->getType(), context_)) {
      return {.kind = EndPlace::Kind::kCell, .base = to};
    }
    const clang::FieldDecl *part = PartOf(to);
    if (part == nullptr) {
      part = FieldAtOnce(u->getSubExpr());
    }
    bool is_part = part != nullptr;  // of this type (ComputeCast)
    return {.kind = is_part ? EndPlace::Kind::kField : EndPlace::Kind::kWhole,
            .base = Whole(to),
            .field = is_part ? part : nullptr};
  }
  if (const auto *element = llvm::dyn_cast<clang::ArraySubscriptExpr>(e)) {
    // Of the object, but which part is not known.
    return {.base = Whole(ValueOf(element->getBase(), state))};
  }
  return {};
}

EndPlace Walk::PlaceOfVariable(const VarDecl *absl_nonnull variable,
                               const EndState &state) {
  auto it = state.variables.find(variable);
  if (!IsStruct(variable->getType())) {
    bool is_cell = it != state.variables.end() &&
                   it->second.Is(Kind::kObject) &&
                   IsScalarNumber(variable->getType());
    return is_cell ? EndPlace{.kind = EndPlace::Kind::kCell, .base = it->second}
                   : EndPlace{.kind = EndPlace::Kind::kVariable,
                              .variable = variable};
  }
  if (it != state.variables.end()) {
    return {.kind = EndPlace::Kind::kWhole, .base = it->second};
  }
  Kind kind = variable->hasGlobalStorage() ? Kind::kTable : Kind::kUnknown;
  return {.kind = EndPlace::Kind::kWhole,
          .base = {.kind = kind, .decl = variable}};
}

EndValue Walk::AddressOf(const Expr *absl_nonnull e,
                         const EndState &state) const {
  e = e->IgnoreParens();
  if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(e)) {
    if (llvm::isa<FunctionDecl>(ref->getDecl())) {
      return {.kind = Kind::kFunction, .decl = ref->getDecl()};
    }
    if (const auto *variable = llvm::cast<VarDecl>(ref->getDecl());
        variable->hasGlobalStorage()) {
      return {.kind = Kind::kTable, .decl = variable->getCanonicalDecl()};
    }
  }
  EndPlace place = PlaceOf(e, state);
  EndValue base = place.base;
  if (const clang::FieldDecl *field = place.field;
      field != nullptr && base.Is(Kind::kObject) &&
      field->getType()->isScalarType()) {
    base.decl = field;
  }
  if (base.Is(Kind::kTable)) {
    runner_.AddRoot(ABSL_DIE_IF_NULL(base.decl));  // a part of it goes somewhere
    return {};
  }
  return base;
}

EndValue Walk::LoadOfTable(const EndPlace &place) const {
  const auto *table = llvm::cast<VarDecl>(place.base.decl);
  const Expr *init = table->getAnyInitializer();
  const auto *list = init == nullptr
                         ? nullptr
                         : llvm::dyn_cast<clang::InitListExpr>(
                               init->IgnoreParenImpCasts());
  if (list == nullptr || !table->getType().isConstQualified()) {
    runner_.AddRoot(table);
    return {};
  }
  auto fields = FieldsOf(list);
  auto it = fields.find(place.field->getNameAsString());
  // Not one of a struct that is in the table.
  if (it == fields.end() || RecordKey(list->getType()->getAsRecordDecl()) !=
                                RecordKey(place.field->getParent())) {
    runner_.AddRoot(table);
    return {};
  }
  const Expr *value = it->second->IgnoreParenCasts();
  if (const Expr *addressed = AddressedBy(value)) {
    value = addressed->IgnoreParens();
  }
  if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(value);
      ref != nullptr && llvm::isa<FunctionDecl>(ref->getDecl())) {
    return {.kind = Kind::kFunction, .decl = ref->getDecl()};
  }
  if (llvm::isa<clang::ImplicitValueInitExpr>(value) ||
      IsNullExpr(it->second, table->getASTContext())) {
    return {.kind = Kind::kNull};
  }
  runner_.AddRoot(table);
  return {};
}

// `name` of `object` may be `value` from now on, or what it was.
void Walk::AddMaybe(EndObject &object, const std::string &name,
                    const EndValue &value) const {
  if (value.Is(Kind::kNull)) {
    return;
  }
  if (value.Is(Kind::kFunction) || value.Is(Kind::kTable)) {
    runner_.AddRoot(ABSL_DIE_IF_NULL(value.decl));  // no path finds it there
  }
  std::string key = MaybeKey(name);
  // The one without a number is for what is not known. It may be there, and
  // say that it may be an address in arguments (GiveMaybe).
  object.fields.try_emplace(key);
  if (!value.Is(Kind::kObject)) {
    return;
  }
  for (int i = 0; i < kMostInField; ++i) {
    auto [it, is_new] =
        object.fields.try_emplace(absl::StrCat(key, i), value);
    if (is_new || it->second == value) {
      return;
    }
  }
  // A loop that puts a new one in would never come to an end.
  runner_.Refuse(call_.f->where,
                 absl::StrCat("puts too many in one of two ", name),
                 called_by_);
}

// The name of the field that `key` of EndObject::fields is of.
std::string NameIn(const std::string &key) {
  return key.substr(0, key.find(kMaybe));
}

// `name` of `object` is known to be `value`, or only to be that or another.
void Walk::SetField(EndObject &object, const std::string &name,
                    const EndValue &value) const {
  if (!runner_.HasOne(object.record, name)) {
    AddMaybe(object, name, value);
    return;
  }
  absl::erase_if(object.fields,
                 [&](const auto &each) { return NameIn(each.first) == name; });
  object.fields[name] = value;
}

// The struct that `object` is turned out to be a greater one, which may have
// more than one of a field.
void Walk::Reconsider(EndObject &object) const {
  std::vector<std::pair<std::string, EndValue>> known(object.fields.begin(),
                                                      object.fields.end());
  for (const auto &[name, value] : known) {
    if (NameIn(name) == name && !runner_.HasOne(object.record, name)) {
      object.fields.erase(name);
      AddMaybe(object, name, value);
    }
  }
}

// `name` of `base` is loaded: what it may be has more than one name then.
// Returns whether it may be an address in arguments.
bool Walk::GiveMaybe(const EndValue &base, const std::string &name,
                     EndState &state) {
  std::vector<EndValue> given;
  bool may_be_args = false;
  for (auto &[key, value] : state.At(base).fields) {
    if (key == name || NameIn(key) != name || !value.Is(Kind::kObject)) {
      continue;
    }
    may_be_args |= IsInArgs(value, state);
    if (value.object != base.object && !IsInside(value, state)) {
      given.push_back(std::exchange(value, {}));
    }
  }
  if (may_be_args) {
    // So that the next load of it knows that too.
    EndValue inside = state.Add(OfUnknownType(true));
    state.At(base).fields[MaybeKey(name)] = inside;
  }
  EscapeAll(call_.f->decl->getBody(), std::move(given), state);
  return may_be_args;
}

EndValue Walk::LoadField(const EndPlace &place, QualType type,
                         EndState &state) {
  std::string name = place.FieldName();
  if (!place.base.Is(Kind::kObject)) {
    if (IsVoidPtrType(type) &&
        IsSlot(OwnerOf(ABSL_DIE_IF_NULL(place.field)))) {
      return state.Add(OfUnknownType(true));
    }
    return Named(place.base.Is(Kind::kTable) ? LoadOfTable(place) : EndValue{},
                 type, state);
  }
  if (name == kEnd) {
    return {.kind = Kind::kEnd, .object = place.base.object};
  }
  bool may_be_args = GiveMaybe(place.base, name, state);
  auto known = state.At(place.base).fields.find(name);
  if (known != state.At(place.base).fields.end()) {
    return known->second;
  }
  if (const EndValue &sent = state.At(place.base).sent;
      name == kArgsOfRequest && sent.Is(Kind::kObject) &&
      !state.At(sent).end_set) {
    return sent;
  }
  return FindField(name, place.base, type, may_be_args, state);
}

// Whether the path knows each address that it put in `object`.
bool IsAllKnown(const EndObject &object) {
  // What was sent has lost them (Depart).
  return object.fresh && object.flight < Flight::kMaybe;
}

// What `name` of `base`, of which the path does not know, is.
EndValue Walk::FindField(const std::string &name, const EndValue &base,
                         QualType type, bool may_be_args, EndState &state) {
  EndObject object = state.At(base);
  bool is_one = runner_.HasOne(object.record, name) &&
                !object.fields.contains(MaybeKey(name));
  // Else it is looked at as another struct.
  bool is_field = runner_.CountOf(object.record, name) > 0;
  if (object.zeroed && is_field && !object.fields.contains(MaybeKey(name))) {
    return {.kind = Kind::kNull};
  }
  EndValue found;
  if (IsVoidPtrType(type)) {
    bool is_known = IsAllKnown(object) && !may_be_args && is_field;
    bool may_hold = runner_.HoldsArgs(object.record) ||
                    IsSlot(object.record);
    found = state.Add(OfUnknownType(may_hold && !is_known));
  } else {
    found = Named({}, type, state);
  }
  if (!found.Is(Kind::kObject)) {
    return found;
  }
  if (runner_.IsKeptClean(name) && !object.stale &&
      (object.others || object.last_reference)) {
    state.At(found).end_set = false;
    state.At(found).flight = Flight::kHome;
    state.At(found).others = object.others;
    state.At(found).flags_known = true;
  }
  // Another thread may change what others have, but the arguments of a request.
  if (is_one && (!object.others || name == kArgsOfRequest)) {
    state.At(base).fields[name] = found;
  }
  return found;
}

// Whether `field` is a flag of a fuse_args.
bool IsFlagOfArgs(const clang::FieldDecl &field) {
  return field.getType()->isBooleanType() && OwnerOf(&field) == "fuse_args";
}

// A flag of arguments that were zeroed is 0 until somebody sets it, which for
// those of IsSetByOwners is who made them, before others have them.
EndValue Walk::LoadFlag(const EndPlace &place, const EndState &state) {
  if (place.field == nullptr || !place.base.Is(Kind::kObject) ||
      !IsFlagOfArgs(*place.field)) {
    return {};
  }
  const EndObject &object = state.heap[static_cast<size_t>(place.base.object)];
  std::string name = place.FieldName();
  return object.flags_known && !object.flags_set.contains(name) &&
                 runner_.IsSetByOwners(name)
             ? Number(false)
             : EndValue{};
}

// The same of kSteadyField, which others may not set to anything.
void Walk::SetSteady(const EndPlace &place, const EndValue &value,
                     EndState &state) {
  if (place.base.Is(Kind::kObject) && !state.At(place.base).others &&
      runner_.HasOne(state.At(place.base).record, kSteadyField)) {
    state.At(place.base).steady = TruthOf(value, state);
  } else {
    runner_.SetForOthers(std::string(kSteadyField));
  }
}

void Walk::SetFlag(const EndPlace &place, const EndValue &value,
                   EndState &state) {
  if (place.FieldName() == kSteadyField) {
    SetSteady(place, value, state);
    return;
  }
  if (!IsFlagOfArgs(*place.field) || value.Is(Kind::kZero)) {
    return;
  }
  std::string name = place.FieldName();
  if (!place.base.Is(Kind::kObject)) {
    runner_.SetForOthers(name);
    return;
  }
  EndObject &object = state.At(place.base);
  if (object.others || object.flight != Flight::kHome) {
    runner_.SetForOthers(name);
  }
  object.flags_set.insert(name);
}

std::optional<EndValue> Walk::Load(const EndPlace &place, QualType type,
                                   EndState &state) {
  if (place.base.Is(Kind::kNull) || place.base.Is(Kind::kError)) {
    return std::nullopt;
  }
  if (place.kind == EndPlace::Kind::kVariable) {
    if (auto it = state.variables.find(place.variable);
        it != state.variables.end()) {
      return it->second;
    }
    if (place.variable->hasLocalStorage() &&
        !body_.addressed.contains(place.variable)) {
      return Named({}, type, state);  // a caller that is not followed gave it
    }
  }
  if (place.kind == EndPlace::Kind::kCell) {
    return LoadCell(place.base.object, state);
  }
  if (place.base.Is(Kind::kObject) && runner_.IsSteady(place.FieldName())) {
    return FromTruth(state.At(place.base).steady);
  }
  if (type->isBooleanType()) {
    return LoadFlag(place, state);
  }
  if (!type->isPointerType()) {
    return EndValue{};
  }
  if (place.kind == EndPlace::Kind::kField) {
    return LoadField(place, type, state);
  }
  // The kernel may have put an address in arguments there.
  return IsVoidPtrType(type) ? state.Add(OfUnknownType(true))
                             : Named({}, type, state);
}

bool Walk::Store(const Expr *absl_nonnull at, const EndPlace &place,
                 const EndValue &value, EndState &state) {
  if (place.base.Is(Kind::kNull) || place.base.Is(Kind::kError)) {
    return false;
  }
  if (place.kind == EndPlace::Kind::kField) {
    StoreField(at, place, value, state);
    return true;
  }
  if (place.kind == EndPlace::Kind::kCell) {
    StoreCell(place.base.object, value, state);
    return true;
  }
  if (const VarDecl *variable = place.variable; variable != nullptr) {
    ForgetVariable(*variable, state);
  }
  if (place.kind == EndPlace::Kind::kVariable &&
      place.variable->hasLocalStorage() &&
      !body_.addressed.contains(place.variable)) {
    state.variables[place.variable] = value;
    return true;
  }
  LoseIn(at, place.variable, value, state);
  if (place.base.Is(Kind::kObject)) {
    // Which part of it was written is not known, but of what type.
    const auto *assign = llvm::dyn_cast<BinaryOperator>(at);
    StoreStruct(at, place.base,
                assign == nullptr ? QualType() : assign->getLHS()->getType(),
                state);
  }
  return true;
}

// The links in what `value`, of the type `type`, points to were set.
void Walk::ForgetLinks(const EndValue &value, QualType type,
                       EndState &state) const {
  if (!value.Is(Kind::kObject)) {
    return;
  }
  for (const auto &[name, count] :
       CountFields(ABSL_DIE_IF_NULL(RecordOf(type)))) {
    SetField(state.At(value), name, {});
  }
}

void Walk::Give(const Stmt *absl_nonnull at, const EndValue &value,
                QualType type, EndState &state) {
  if (value.Is(Kind::kObject) && IsLink(type) &&
      runner_.HoldsArgs(state.At(value).record)) {
    AddToList(at, value, state);
    return;
  }
  Lose(at, value, state);
}

// Bytes that are not known were written over `object`.
void Walk::ForgetFlags(EndObject &object) {
  if (object.others) {
    runner_.SetForOthers(std::string(kAnyFlag));
  }
  object.flags_known = false;
}

// Whether a write of `type`, null where that is not known, through a pointer to
// it may change a flag of a fuse_args in `object`. A number or a pointer is none
// where the pointer was not made of one to arguments (ForgetCast).
bool Walk::MayWriteFlags(const EndObject &object, QualType type) const {
  return type.isNull() || IsStruct(type) || type->isBooleanType() ||
         type->isAnyCharacterType() || runner_.HoldsArgs(object.record);
}

// `value` becomes a pointer of the type `to`, which may be written through.
void Walk::ForgetCast(const EndValue &value, QualType to, EndState &state) {
  QualType written = to->getPointeeType();
  if (!value.Is(Kind::kObject) || PartOf(value) != nullptr ||
      written.isConstQualified() ||
      written->isVoidType() || IsStruct(written)) {
    return;
  }
  const EndObject &object = state.At(value);
  if (object.record.empty() || runner_.HoldsArgs(object.record)) {
    ForgetFlags(state.At(value));
  }
}

// Something of `type`, null where that is not known, in `base` is written. What
// was copied there has escaped (ComputeCast).
void Walk::StoreStruct(const Expr *absl_nonnull at, const EndValue &base,
                       QualType type, EndState &state) {
  if (type.isNull() || !IsStruct(type) ||
      runner_.types().IsNonCbTracked(type)) {
    if (MayWriteFlags(state.At(base), type)) {
      ForgetFlags(state.At(base));
    }
    Escape(at, base, state);
    return;
  }
  // A struct that can have no `end`, request or arguments in it: all it may
  // change are the other pointers.
  if (state.At(base).flight == Flight::kFlight) {
    Refuse(at, "modifies object after async send");
  }
  EndObject &object = state.At(base);
  object.zeroed = false;
  // Which of them in `base` was written is not known.
  for (const auto &[name, count] : CountFields(ABSL_DIE_IF_NULL(RecordOf(type)))) {
    if (auto was = object.fields.extract(name); !was.empty()) {
      AddMaybe(object, name, was.mapped());
      AddMaybe(object, name, {});
    }
  }
}

// Whether no pointer in what is copied from `place`, a struct `type`, may be an
// address in arguments: who has the copy does not know that it may be one.
bool Walk::MayCopy(const EndPlace &place, QualType type,
                   const EndState &state) {
  if (!HasSlot(type)) {
    return true;
  }
  auto copied = CountFields(ABSL_DIE_IF_NULL(RecordOf(type)));
  if (!place.base.Is(Kind::kObject)) {
    return false;
  }
  const EndObject &from = state.heap[static_cast<size_t>(place.base.object)];
  return IsAllKnown(from) &&
         absl::c_none_of(from.fields, [&](const auto &each) {
           return copied.contains(NameIn(each.first)) &&
                  IsInArgs(each.second, state);
         });
}

// Whether `value` is, or may be, an address in arguments.
bool Walk::IsInArgs(const EndValue &value, const EndState &state) const {
  return IsInside(value, state) ||
         (value.Is(Kind::kObject) &&
          runner_.HoldsArgs(
              state.heap[static_cast<size_t>(value.object)].record));
}

// Whether who loads a pointer from the field `place` knows that it may be
// `value`: by the type of the field, or by that of the struct it is in.
bool Walk::MayHold(const EndPlace &place, const EndValue &value,
                   const EndState &state) const {
  QualType type = place.field->getType();
  if (!IsInArgs(value, state)) {
    return true;
  }
  QualType to = type->getPointeeType();
  return (runner_.IsFollowed(to) &&
          runner_.HoldsArgs(runner_.RecordNameOf(to))) ||
         (IsVoidPtrType(type) &&
          (value.object == place.base.object ||
           IsSlot(OwnerOf(ABSL_DIE_IF_NULL(place.field)))));
}

void Walk::StoreField(const Expr *absl_nonnull at, const EndPlace &place,
                      const EndValue &value, EndState &state) {
  std::string name = place.FieldName();
  if (name == kEnd) {
    Arm(at, place.base, value, state);
    return;
  }
  if (name == kArgsOfRequest) {
    Attach(at, place.base, value, state);
    return;
  }
  SetFlag(place, value, state);
  if (!MayHold(place, value, state)) {
    Refuse(at, absl::StrCat("puts an address in arguments in ", name));
  }
  if (!place.base.Is(Kind::kObject)) {
    Escape(at, value, state);
    return;
  }
  if (state.At(place.base).flight == Flight::kFlight) {
    Refuse(at, "modifies object after async send");
  }
  if (IsStruct(place.field->getType())) {
    StoreStruct(at, place.base, place.field->getType(), state);
    return;
  }
  if (!place.field->getType()->isPointerType()) {
    return;
  }
  EndObject &object = state.At(place.base);
  if (IsLink(place.field->getType())) {
    // Who changes the list may change this too.
    SetField(object, name, {});
    Escape(at, value, state);
    return;
  }
  if (!object.others) {
    SetField(object, name, value);
    return;
  }
  object.fields.erase(name);
  if (!runner_.IsKeptClean(name) || !value.Is(Kind::kObject)) {
    Escape(at, value, state);
    return;
  }
  EscapeAll(at, KeepClean(at, value, "keeps", name, state), state);
}

// ---- What is done to arguments ----

void Walk::Suspect(const EndValue &args, EndState &state) {
  const EndObject *changed = &state.At(args);
  for (EndObject &other : state.heap) {
    if (&other != changed && other.others) {
      other.end_set = true;
      other.flight = std::max(other.flight, Flight::kMaybe);
    }
  }
}

void Walk::Arm(const Expr *absl_nonnull at, const EndValue &args,
               const EndValue &value, EndState &state) {
  if (!value.Is(Kind::kFunction)) {
    Refuse(at, "sets end to what is no function");
    return;
  }
  runner_.AddEnd(llvm::cast<FunctionDecl>(value.decl));
  if (!args.Is(Kind::kObject)) {
    Refuse(at, "sets end of unknown arguments");
    return;
  }
  EndObject &object = state.At(args);
  if (object.freed || object.flight != Flight::kHome) {
    Refuse(at, "sets end on object after async send");
  } else if (object.others) {
    Refuse(at, "sets end of arguments that others may have");
  }
  if (!runner_.HasOne(object.record, kEnd)) {
    Refuse(at, "sets end of one of more arguments in a struct");
  }
  object.end_set = true;
  if (!object.fresh) {
    Suspect(args, state);
  }
}

void Walk::Attach(const Expr *absl_nonnull at, const EndValue &request,
                  const EndValue &args, EndState &state) {
  constexpr std::string_view kOther =
      "attaches args to non-fresh req or wrong args";
  if (!request.Is(Kind::kObject)) {
    Refuse(at, kOther);
    return;
  }
  if (args.Is(Kind::kNull) && !state.At(request).others) {
    EndValue &was = state.At(request).fields[std::string(kArgsOfRequest)];
    if (was.Is(Kind::kObject)) {
      state.At(was).attached = false;
    }
    was = args;
    return;
  }
  if (!args.Is(Kind::kObject)) {
    Refuse(at, kOther);
    return;
  }
  EndObject &object = state.At(args);
  if (object.freed || object.attached || object.flight >= Flight::kMaybe) {
    Refuse(at, "may send more than once");
  } else if (object.others && object.end_set) {
    Refuse(at, "sends arguments that others may have");
  }
  if (!runner_.HasOne(object.record, kEnd) ||
      !runner_.HasOne(state.At(request).record, kArgsOfRequest)) {
    Refuse(at, "sends one of more arguments in a struct");
  }
  if (state.At(request).others) {
    EscapeAll(at, Depart(at, request, args, state), state);
    return;
  }
  EndValue &attached = state.At(request).fields[std::string(kArgsOfRequest)];
  if (attached.Is(Kind::kObject)) {
    state.At(attached).attached = false;
  }
  attached = args;
  object.attached = true;
}

std::vector<EndValue> Walk::Depart(const Stmt *absl_nonnull at,
                                   const EndValue &request,
                                   const EndValue &args, EndState &state) {
  EndValue &sent = state.At(request).sent;
  if (sent.Is(Kind::kObject)) {
    state.At(sent).kept = true;  // it may have been read with these
  }
  sent = Whole(args);
  EndObject &object = state.At(args);
  object.attached = false;
  if (!object.end_set) {
    object.flight = std::max(object.flight, Flight::kOut);
    return {};
  }
  if (object.flight >= Flight::kMaybe) {
    Refuse(at, "may send more than once");
  }
  object.flight = Flight::kFlight;
  if (!object.fresh) {
    Suspect(args, state);
  }
  return TakeFields(args, state);  // `end` has them
}

void Walk::Release(const EndValue &request, EndState &state) {
  // FR_FINISHED says nothing of one that may have had it from the start.
  if (state.At(request).unfinished || state.At(request).freed) {
    state.At(request).sent = {};
  }
}

// Others find `object` with the flags that it has now, which LoadField takes for
// those of IsSetByOwners; and one of them may have it alone, and set more.
void Walk::GiveFlags(EndObject &object) {
  for (const std::string &flag : object.flags_set) {
    runner_.SetForOthers(flag);
  }
  if (!object.flags_known) {
    runner_.SetForOthers(std::string(kAnyFlag));
  }
  object.flags_known = false;
}

std::vector<EndValue> Walk::KeepClean(const Stmt *absl_nonnull at,
                                      const EndValue &args,
                                      std::string_view why,
                                      const std::string &field,
                                      EndState &state) {
  EndObject &object = state.At(args);
  if (object.end_set) {
    Refuse(at, absl::StrCat(why, " arguments with an end in ", field));
  }
  if (object.others) {
    // Who has the last reference to each of two would send them.
    Refuse(at, absl::StrCat(why, " arguments that others may have in ", field));
  }
  GiveFlags(object);
  object.others = true;
  object.fresh = false;
  return TakeFields(args, state);
}

void Walk::EscapeAll(const Stmt *absl_nonnull at, std::vector<EndValue> work,
                     EndState &state) {
  absl::flat_hash_set<int> seen;
  while (!work.empty()) {
    EndValue each = work.back();
    work.pop_back();
    if (each.Is(Kind::kTable) || each.Is(Kind::kFunction)) {
      runner_.AddRoot(ABSL_DIE_IF_NULL(each.decl));
    }
    if (!each.Is(Kind::kObject) || !seen.insert(each.object).second) {
      continue;
    }
    if (state.At(each).flight == Flight::kFlight) {
      Refuse(at, "gives others object after async send");
    }
    EscapeFields(at, each, state, work);
    EndObject &object = state.At(each);
    object.others = true;
    object.fresh = false;
    object.zeroed = false;
    object.end_set = true;
    object.flight = std::max(object.flight, Flight::kMaybe);
  }
}

// What `value` leads to goes to `work`, but for arguments.
void Walk::EscapeFields(const Stmt *absl_nonnull at, const EndValue &value,
                        EndState &state, std::vector<EndValue> &work) {
  absl::btree_map<std::string, EndValue> fields =
      std::exchange(state.At(value).fields, {});
  for (const auto &[name, field] : fields) {
    bool is_object = field.Is(Kind::kObject);
    std::vector<EndValue> taken;
    if (is_object && name == kArgsOfRequest && state.At(field).attached) {
      taken = Depart(at, value, field, state);
    } else if (is_object && runner_.IsKeptClean(name)) {
      taken = KeepClean(at, field, "gives others", name, state);
    } else if (name != kArgsOfRequest) {
      taken = {field};
    }
    work.insert(work.end(), taken.begin(), taken.end());
  }
}

// Whether `callee`, which is not of fs/fuse, is given an iterator by `call`, and
// may give it bytes back.
bool MayPutBack(const CallExpr &call, const FunctionDecl &callee,
                const FuseProgram &ours) {
  return absl::c_any_of(call.arguments(),
                        [](const Expr *absl_nonnull arg) {
                          const clang::RecordDecl *record =
                              RecordOf(arg->IgnoreParenCasts()->getType());
                          return record != nullptr &&
                                 RecordKey(record) == "iov_iter";
                        }) &&
         !ours.IsDeclaredAs(callee, kTakes);
}

// ---- Calls ----

void Walk::Call(const CallExpr &call, EndState state, States &after) {
  if (NameOfLvalue(call.getCallee()->IgnoreParenImpCasts()) == kEnd) {
    CallEnd(call, std::move(state), after);
    return;
  }
  std::vector<EndValue> args;
  for (const Expr *arg : call.arguments()) {
    args.push_back(ValueOf(arg, state));
  }
  const FunctionDecl *callee = call.getDirectCallee();
  if (EndValue value = ValueOf(call.getCallee(), state);
      callee == nullptr && value.Is(Kind::kFunction)) {
    callee = llvm::cast<FunctionDecl>(value.decl);
  }
  if (callee != nullptr) {
    const FuseFunction *f = runner_.Find(callee);
    if (f != nullptr || MayPutBack(call, *callee, runner_.ours())) {
      ForgetIterators(state);
    }
    if (f != nullptr) {
      CallOurs(call, *f, args, std::move(state), after);
      return;
    }
    if (!CallSplits(call, *callee, args, state, after)) {
      CallOther(call, *callee, args, std::move(state), after);
    }
    return;
  }
  for (unsigned i = 0; i < args.size(); ++i) {
    Give(&call, args[i], call.getArg(i)->getType(), state);
  }
  EndValue result = Named({}, call.getType(), state);
  Keep(&call, std::move(state), result, after);
}

void Walk::CallEnd(const CallExpr &call, EndState state, States &after) {
  EndValue end = ValueOf(call.getCallee(), state);
  EndObject *request = nullptr;
  for (EndObject &object : state.heap) {
    auto it = object.fields.find(kArgsOfRequest);
    if (end.Is(Kind::kEnd) && it != object.fields.end() &&
        it->second.object == end.object) {
      request = &object;
    }
  }
  if (request == nullptr) {
    Refuse(&call, "calls end without a known fuse_req");
  } else if (request->freed) {
    Refuse(&call, "calls end after freeing fuse_req");
  } else if (!request->finished) {
    Refuse(&call, "calls end without atomic FR_FINISHED gate");
  } else if (request->ended) {
    Refuse(&call, "may call end more than once");
  } else {
    request->ended = true;
  }
  for (const Expr *arg : call.arguments()) {
    if (EndValue args = ValueOf(arg, state);
        IsFuseArgsPointer(arg->getType()) &&
        (!args.Is(Kind::kObject) || args.object != end.object)) {
      Refuse(&call, "calls end with other arguments");
    }
  }
  for (const Expr *arg : call.arguments()) {
    Escape(&call, ValueOf(arg, state), state);
  }
  Keep(&call, std::move(state), {}, after);
}

// Whether `args` came to this function as a fuse_args, and so are no more its
// than those of who calls it; whom it tells what became of them.
bool Walk::IsForwarded(const EndValue &args) const {
  if (call_.f->decl->getReturnType()->isVoidType()) {
    return false;
  }
  for (unsigned i = 0; i < call_.f->decl->getNumParams(); ++i) {
    if (i < call_.args.size() && call_.args[i] == args &&
        IsFuseArgsPointer(call_.f->decl->getParamDecl(i)->getType())) {
      return true;
    }
  }
  return false;
}

// Marks those of `heap`, the objects `given` to a function, that a request of
// `state` points to that it is not given, so that it cannot wait for it.
void HoldSent(const EndState &state, const std::vector<int> &given,
              std::vector<EndObject> &heap) {
  for (size_t i = 0; i < state.heap.size(); ++i) {
    auto args = absl::c_find(given, state.heap[i].sent.object);
    if (args != given.end() &&
        !absl::c_linear_search(given, static_cast<int>(i))) {
      heap[static_cast<size_t>(args - given.begin())].held = true;
    }
  }
}

// Whether `call` is not followed, as it is given nothing that a path knows but
// cells. Those it may change. It is where it makes a size of what an iterator
// has, as the least of two.
bool Walk::PassesOver(const CallExpr &call, const FuseFunction &callee,
                      const std::vector<EndValue> &args, EndState &state) {
  auto is_cell = [&](const EndValue &v) {
    return v.Is(Kind::kObject) && state.At(v).cell;
  };
  bool is_given = absl::c_any_of(args, [&](const EndValue &v) {
    return (v.Is(Kind::kObject) && !is_cell(v)) || v.Is(Kind::kTable) ||
           v.Is(Kind::kFunction);
  });
  bool is_of_size =
      IsSizeType(call.getType(), context_) &&
      absl::c_any_of(callee.stmts, [&](const Stmt *absl_nonnull s) {
        const FunctionDecl *called = CalleeOf(s);
        return called != nullptr &&
               runner_.ours().IsDeclaredAs(*called, kCountsPiece);
      });
  if (!IsOfTrace(callee) &&
      (is_given || is_of_size || runner_.Touches(callee))) {
    return false;
  }
  for (const EndValue &v : args) {
    if (is_cell(v)) {
      Escape(&call, v, state);
    }
  }
  return true;
}

void Walk::CallOurs(const CallExpr &call, const FuseFunction &callee,
                    const std::vector<EndValue> &args, EndState state,
                    States &after) {
  if (PassesOver(call, callee, args, state)) {
    EndValue result = Named({}, call.getType(), state);
    Keep(&call, std::move(state), result, after);
    return;
  }
  EndCall next{.f = &callee};
  for (const EndValue &arg : args) {
    next.args.push_back(Plain(arg));
  }
  // The objects it can get at, in the order they are found.
  std::vector<int> given;
  auto find = [&](EndValue &value) {
    if (!value.HasObject()) {
      return;
    }
    auto it = absl::c_find(given, value.object);
    if (it == given.end()) {
      given.push_back(value.object);
      it = std::prev(given.end());
    }
    value.object = static_cast<int>(it - given.begin());
  };
  for (EndValue &arg : next.args) {
    find(arg);
  }
  // `find` adds to `given`.
  while (next.heap.size() < given.size()) {
    EndObject object =
        state.heap[static_cast<size_t>(given[next.heap.size()])];
    for (auto &[name, value] : object.fields) {
      find(value);
    }
    find(object.sent);
    next.heap.push_back(std::move(object));
  }
  HoldSent(state, given, next.heap);
  const EndRun &run = runner_.RunOf(std::move(next), id_);
  for (const auto &[key, outcome] : run.outcomes) {
    AfterCall(call, run, outcome, given, args, state, after);
  }
}

void Walk::AfterCall(const CallExpr &call, const EndRun &run,
                     const EndOutcome &outcome, const std::vector<int> &given,
                     const std::vector<EndValue> &args, EndState state,
                     States &after) {
  std::vector<int> numbers = given;
  for (size_t i = given.size(); i < outcome.heap.size(); ++i) {
    numbers.push_back(state.Add({}).object);
  }
  auto back = [&](EndValue value) {
    if (value.HasObject()) {
      value.object = numbers[static_cast<size_t>(value.object)];
    }
    return value;
  };
  std::vector<EndObject> before = state.heap;
  for (size_t i = 0; i < outcome.heap.size(); ++i) {
    EndObject object = outcome.heap[i];
    for (auto &[name, value] : object.fields) {
      value = back(value);
    }
    object.sent = back(object.sent);
    object.held = i < given.size() &&
                  before[static_cast<size_t>(given[i])].held;
    state.heap[static_cast<size_t>(numbers[i])] = std::move(object);
  }
  if (TakesAlone(run, outcome)) {
    state.At(args[0]).sent = {};
  }
  for (size_t i = 0; i < given.size(); ++i) {
    const EndObject &was = before[static_cast<size_t>(given[i])];
    const EndObject &is = outcome.heap[i];
    if (!was.fresh && ((is.end_set && !was.end_set) || is.flight > was.flight)) {
      Suspect({.kind = Kind::kObject, .object = given[i]}, state);
    }
  }
  CheckSent(call, run, outcome, args, before);
  EndValue result = Named(back(outcome.result), call.getType(), state);
  Keep(&call, std::move(state), result, after);
}

// Whether `run` is of an UnprovedFacts::takes_alone, and `outcome` is that it
// left the request it was given to who called it.
bool Walk::TakesAlone(const EndRun &run, const EndOutcome &outcome) const {
  const FunctionDecl &f = *run.call.f->decl;
  return outcome.result.Is(Kind::kNonZero) && !run.call.args.empty() &&
         run.call.args[0].Is(Kind::kObject) &&
         absl::c_any_of(runner_.unproved().takes_alone,
                        [&](const KernelFunction &row) {
                          return row.name == NameOf(&f) &&
                                 f.getType().getAsString() == row.type;
                        });
}

// Refuses what `outcome` says of `args` that the path cannot tell.
void Walk::CheckSent(const CallExpr &call, const EndRun &run,
                     const EndOutcome &outcome,
                     const std::vector<EndValue> &args,
                     const std::vector<EndObject> &before) {
  const FunctionDecl *callee = run.call.f->decl;
  bool tells_no_error = callee->getReturnType()->isVoidType() ||
                        outcome.result.Is(Kind::kZero);
  for (unsigned i = 0; i < callee->getNumParams(); ++i) {
    if (!args[i].Is(Kind::kObject)) {
      continue;
    }
    Flight was = before[static_cast<size_t>(args[i].object)].flight;
    Flight is =
        outcome.heap[static_cast<size_t>(run.call.args[i].object)].flight;
    if (was >= Flight::kMaybe && runner_.IsEnd(*run.call.f)) {
      Refuse(&call, absl::StrCat("runs ", run.call.f->where,
                                 " on arguments that it may run on"));
    }
    bool is_sent = was < Flight::kMaybe && is >= Flight::kMaybe;
    if (is_sent && !tells_no_error && !IsForwarded(args[i]) &&
        IsFuseArgsPointer(callee->getParamDecl(i)->getType())) {
      Refuse(&call, absl::StrCat("may pass armed or unknown end to ",
                                 run.call.f->where));
    }
  }
}

bool Walk::CallOfErrors(const CallExpr &call, std::string_view name,
                        const EndValue &arg, const EndState &state,
                        States &after) {
  if (name == "ERR_PTR") {
    std::optional<bool> is_error = TruthOf(arg, state);
    if (is_error.value_or(true)) {
      Keep(&call, state, {.kind = Kind::kError}, after);
    }
    if (!is_error.value_or(false)) {
      Keep(&call, state, {.kind = Kind::kNull}, after);
    }
    return true;
  }
  if (name != "IS_ERR" && name != "PTR_ERR" && name != "PTR_ERR_OR_ZERO") {
    return false;
  }
  if (runner_.IsErrorCall(call) && !arg.Is(Kind::kError) &&
      !arg.Is(Kind::kNull)) {
    Refuse(&call, "PTR_ERR may give a tracked object on");
  }
  if (name == "PTR_ERR") {
    Keep(&call, state, arg.Is(Kind::kError) ? Number(true) : EndValue{}, after);
  } else {
    AskIsError(call, arg, state, after);
  }
  return true;
}

// A call that gives 0 just for what is no error.
void Walk::AskIsError(const CallExpr &call, const EndValue &arg,
                      const EndState &state, States &after) const {
  if (arg.Is(Kind::kObject) &&
      state.heap[static_cast<size_t>(arg.object)].maybe_error) {
    EndState error = state;
    Replace(arg, {.kind = Kind::kError}, error);
    Keep(&call, std::move(error), Number(true), after);
    EndState object = state;
    object.At(arg).maybe_error = false;
    Keep(&call, std::move(object), Number(false), after);
    return;
  }
  EndValue result;
  if (arg.Is(Kind::kError)) {
    result = Number(true);
  } else if (arg.Is(Kind::kNull) || arg.Is(Kind::kObject)) {
    result = Number(false);
  }
  Keep(&call, state, result, after);
}

// A call that asks an iterator for bytes, or how many it has (end_numbers.h).
bool Walk::CallOfIterator(const CallExpr &call, const FunctionDecl &callee,
                          const std::vector<EndValue> &args,
                          const EndState &state, States &after) {
  if (runner_.ours().IsDeclaredAs(callee, kCountsPiece)) {
    Keep(&call, state, {.kind = Kind::kNatural}, after);
    return true;
  }
  if (!runner_.ours().IsDeclaredAs(callee, kTakes)) {
    return false;
  }
  EndState next = state;
  for (const EndValue &arg : args) {
    Escape(&call, arg, next);
  }
  const VarDecl *iterator = LoadedLocal(call.getArg(0));
  bool is_known = iterator != nullptr && !body_.addressed.contains(iterator);
  Keep(&call, next,
       is_known ? EndValue{.kind = Kind::kTaken, .decl = iterator}
                : EndValue{.kind = Kind::kNatural},
       after);
  Keep(&call, std::move(next), {.kind = Kind::kNegative}, after);
  return true;
}

// The calls that a path may leave in more than one state.
bool Walk::CallSplits(const CallExpr &call, const FunctionDecl &callee,
                      const std::vector<EndValue> &args, const EndState &state,
                      States &after) {
  if (std::optional<bool> zeroed =
          AllocCallZeroed(&call, &callee, runner_.ours(), context_)) {
    EndState made = state;
    EndValue object = made.Add({.end_set = !*zeroed,
                                .flight = Flight::kHome,
                                .flags_known = *zeroed,
                                .fresh = true,
                                .others = false,
                                .zeroed = *zeroed,
                                .unfinished = *zeroed});
    EndValue named = Named(object, call.getType(), made);
    Keep(&call, std::move(made), named, after);
    Keep(&call, state, {.kind = Kind::kNull}, after);
    return true;
  }
  if (CallOfIterator(call, callee, args, state, after)) {
    return true;
  }
  if (args.empty() ||
      CallOfErrors(call, NameOf(&callee), args[0], state, after)) {
    return !args.empty();
  }
  std::optional<BitOp> op = BitOpOf(NameOf(&callee));
  if (op.has_value() && args[1].Is(Kind::kObject)) {
    CallOfBit(call, *op, args[1], state, after);
    return true;
  }
  if (NameOf(&callee) == "refcount_dec_and_test" &&
      args[0].Is(Kind::kObject)) {
    DropReference(call, args[0], state, after);
    return true;
  }
  return false;
}

// `call`, of `op`, of the bits that `bits` is the address of.
void Walk::CallOfBit(const CallExpr &call, const BitOp &op,
                     const EndValue &bits, const EndState &state,
                     States &after) const {
  if (!IsOfFinished(call)) {
    Keep(&call, state, {}, after);
    return;
  }
  EndState next = state;
  EndObject &request = next.At(bits);
  if (op.to.has_value() && !request.sent.Is(Kind::kObject)) {
    request.unfinished = false;  // it was not sent yet
  }
  if (!op.asks || (op.to.has_value() && (op.to != true || !op.atomic))) {
    Keep(&call, std::move(next), {}, after);
    return;
  }
  // It was finished.
  EndState last = next;
  Release(bits, last);
  Keep(&call, std::move(last), Number(true), after);
  // It was not, and is where this set it: of two that do, one is the first.
  if (op.to == true) {
    request.finished = true;
    Release(bits, next);
  }
  Keep(&call, std::move(next), Number(false), after);
}

// Whether `call`, of a bit, is of FR_FINISHED of a request.
bool Walk::IsOfFinished(const CallExpr &call) const {
  if (ConstantOf(call.getArg(0), context_) != runner_.finished()) {
    return false;
  }
  const Expr *word = call.getArg(1)->IgnoreParenCasts();
  const Expr *flags = AddressedBy(word);
  return NameOfLvalue(word).empty() && flags != nullptr &&
         NameOfLvalue(flags) == "fuse_req.flags";
}

// refcount_dec_and_test
void Walk::DropReference(const CallExpr &call, const EndValue &arg,
                         const EndState &state, States &after) {
  const Expr *count = AddressedBy(call.getArg(0)->IgnoreParenCasts());
  if (count == nullptr || !runner_.IsCount(NameOfLvalue(count))) {
    Keep(&call, state, {}, after);
    return;
  }
  EndState last = state;
  EndObject &object = last.At(arg);
  if (object.last_reference || object.freed) {
    Refuse(&call, "drops a reference after the last one");
  }
  for (EndObject &other : last.heap) {
    other.stale |= other.others && other.record == object.record &&
                   &other != &object;
  }
  object.last_reference = true;
  if (object.others) {
    // What they set is not known.
    object.fields.clear();
    object.zeroed = false;
  }
  object.others = false;
  Keep(&call, std::move(last), Number(true), after);
  Keep(&call, state, Number(false), after);
}

void Walk::Free(const CallExpr &call, const EndValue &value, EndState &state) {
  EndObject &object = state.At(value);
  if (object.flight == Flight::kFlight) {
    Refuse(&call, "frees object after async send");
  } else if (IsOfRequest(value, state)) {
    Refuse(&call, object.end_set
                      ? "frees arguments with an end that a request points to"
                      : "frees arguments that a request points to");
  } else if (object.inside || (IsSlot(object.record) && !object.fresh)) {
    Refuse(&call, "frees what may be arguments");
  } else if (runner_.HoldsArgs(object.record) && !object.ending &&
             (object.others || object.flight > Flight::kOut)) {
    Refuse(&call, "frees arguments that may be sent");
  }
  if (auto it = object.fields.find(kArgsOfRequest);
      it != object.fields.end() && it->second.Is(Kind::kObject)) {
    state.At(it->second).attached = false;
  }
  object.freed = true;
  Release(value, state);
}

void Walk::Fill(const CallExpr &call, const EndValue &value, EndState &state) {
  constexpr unsigned kArgs = 3;  // what, with what, and how much
  if (call.getNumArgs() != kArgs) {
    Refuse(&call, "memsets with other arguments than memset has");
    return;
  }
  EndObject &object = state.At(value);
  if (object.flight >= Flight::kMaybe &&
      runner_.HoldsArgs(object.record)) {
    Refuse(&call, "memsets object after async send");
  }
  const Expr *to = call.getArg(0)->IgnoreParenCasts();
  bool is_whole =
      to->getType()->isPointerType() &&
      ConstantOf(call.getArg(1), context_) == 0 &&
      ConstantOf(call.getArg(2), context_).value_or(0) >=
          SizeOf(to->getType()->getPointeeType(), context_) &&
      runner_.types().IsNonCbTracked(to->getType()->getPointeeType());
  if (!is_whole) {
    Escape(&call, value, state);
    return;
  }
  if (object.others &&
      runner_.types().HasValBit(to->getType()->getPointeeType(),
                                kEndRequestBit)) {
    // It may be finished, or in use.
    Refuse(&call, "memsets a request that others may have");
  }
  std::string part = runner_.RecordNameOf(to->getType());
  absl::erase_if(object.fields, [&](const auto &field) {
    return runner_.CountOf(part, field.first) > 0;
  });
  if (runner_.CountOf(part, std::string(kEnd)) > 0 &&
      runner_.HasOne(object.record, kEnd)) {
    object.end_set = false;
    object.flags_known = true;
    object.flags_set.clear();
  }
}

void Walk::AddToList(const Stmt *absl_nonnull at, const EndValue &value,
                     EndState &state) {
  EndObject &object = state.At(value);
  if (!runner_.HoldsArgs(object.record)) {
    Escape(at, value, state);
    return;
  }
  if (object.flight != Flight::kHome || object.others || object.attached) {
    Refuse(at, "puts arguments in a list that may be sent already");
  }
  GiveFlags(object);
  // Whoever takes them out may send them.
  object.others = true;
  object.fresh = false;
  object.end_set = true;
  EscapeAll(at, TakeFields(value, state), state);
}

// `value` is taken from the list that it is in by `link`. By another link it
// stays in the one that it was found in.
void Walk::TakeFromList(const EndValue &value, std::string_view link,
                        EndState &state) {
  if (state.At(value).listed.empty() || state.At(value).listed != link) {
    return;
  }
  // Another one that was found in a list may be the same.
  for (EndObject &other : state.heap) {
    other.listed.clear();
  }
  state.At(value).others = false;
}

// `call` puts the first of `args` in a list beside the second.
void Walk::PutInList(const CallExpr &call, const std::vector<EndValue> &args,
                     EndState &state) {
  AddToList(&call, args[0], state);
  for (unsigned i = 0; i < 2; ++i) {
    ForgetLinks(args[i], call.getArg(i)->getType(), state);
  }
  if (args[1].Is(Kind::kObject) &&
      runner_.HoldsArgs(state.At(args[1]).record)) {
    AddToList(&call, args[1], state);
  }
}

// What the kernel's functions do to an object, those of which that is not said
// by their row alone. False for any other.
bool Walk::CallOnObject(const CallExpr &call, std::string_view name,
                        const std::vector<EndValue> &args, EndState &state) {
  constexpr std::array<std::string_view, 6> kStartsPart = {
      "INIT_LIST_HEAD", "init_waitqueue_head", "__init_waitqueue_head",
      "RB_CLEAR_NODE",  "refcount_set",        "refcount_inc"};
  if (args.empty() || !args[0].Is(Kind::kObject)) {
    return !args.empty() && (name == "kfree" || name == "__builtin_expect");
  }
  if (name == "list_empty") {
    return true;
  }
  if (absl::c_linear_search(kStartsPart, name)) {
    ForgetLinks(args[0], call.getArg(0)->getType(), state);
    return true;
  }
  if (name == "list_del" || name == "list_del_init" || name == "rb_erase") {
    TakeFromList(args[0], LinkAt(call.getArg(0)), state);
    ForgetLinks(args[0], call.getArg(0)->getType(), state);
    return true;
  }
  if (name.starts_with("list_add") || name.starts_with("list_move")) {
    PutInList(call, args, state);
    return true;
  }
  if (name == "kfree") {
    Free(call, args[0], state);
    return true;
  }
  if (IsMemsetName(name)) {
    Fill(call, args[0], state);
    return true;
  }
  return false;
}

// What a call may come to that returns one of `constants`; anything for none.
std::vector<EndValue> ResultsOf(const std::vector<int64_t> &constants) {
  std::vector<EndValue> results;
  if (absl::c_linear_search(constants, 0)) {
    results.push_back(Number(false));
  }
  if (absl::c_any_of(constants, [](int64_t each) { return each != 0; })) {
    EndValue result = Number(true);
    result.is_int = absl::c_all_of(constants, [](int64_t each) {
      return each == 0 || static_cast<int32_t>(each) != 0;
    });
    results.push_back(result);
  }
  if (results.empty()) {
    results.emplace_back();
  }
  return results;
}

// Whether nobody has more of what `call` is given after it than before, where
// an address that it returns is not used.
bool Walk::OnlyReads(const CallExpr &call, const FunctionDecl &callee) const {
  if (const KernelFunction *row = runner_.ours().RowOf(callee)) {
    return row->does == Handling::kReads;
  }
  return !body_.path->used.contains(&call) &&
         runner_.ours().OnlyReads(callee);
}

// `callee`, of which is not known what it does with them, is given `args`.
void Walk::GiveAll(const CallExpr &call, const FunctionDecl &callee,
                   const std::vector<EndValue> &args, EndState &state) {
  bool keeps_to_part = absl::c_any_of(
      runner_.unproved().keeps_to_part, [&](const KernelFunction &row) {
        return runner_.ours().IsDeclaredAs(callee, row);
      });
  for (unsigned i = 0; i < args.size(); ++i) {
    bool is_slot = args[i].Is(Kind::kObject) && IsSlot(state.At(args[i]).record);
    if (is_slot ||
        (IsInside(args[i], state) && !IsByteCopyName(NameOf(&callee)))) {
      Refuse(&call, absl::StrCat("gives what may be arguments to ",
                                 NameOf(&callee), ", which needs a row"));
      continue;
    }
    if (IsInside(args[i], state)) {
      continue;  // who copies bytes there gives the address to nobody
    }
    if (!keeps_to_part || !IsOfPart(call.getArg(i), runner_.ours())) {
      Give(&call, args[i], call.getArg(i)->getType(), state);
    }
  }
}

void Walk::CallOther(const CallExpr &call, const FunctionDecl &callee,
                     const std::vector<EndValue> &args, EndState state,
                     States &after) {
  std::string_view name = NameOf(&callee);
  if (name == "kmem_cache_free" && args[1].Is(Kind::kObject)) {
    Free(call, args[1], state);
  } else if (!CallOnObject(call, name, args, state) &&
             !OnlyReads(call, callee)) {
    GiveAll(call, callee, args, state);
  }
  bool is_first = name == "__builtin_expect" || IsByteCopyName(name) ||
                  IsMemsetName(name);
  EndValue result = is_first
                        ? args[0]
                        : Named({}, call.getType(), state);
  if (!result.Is(Kind::kUnknown) || !body_.path->used.contains(&call)) {
    Keep(&call, std::move(state), result, after);
    return;
  }
  for (const EndValue &each :
       ResultsOf(runner_.ours().ReturnsOf(callee))) {
    Keep(&call, state, each, after);
  }
}

// ---- All functions ----

const EndBody &Runner::BodyOf(const FuseFunction &f) {
  std::unique_ptr<EndBody> &body = bodies_[&f];
  if (body == nullptr) {
    body = std::make_unique<EndBody>(
        EndBody{.f = &f, .path = PathBodyOf(f.decl)});
    ParentCollector parents;
    parents.TraverseStmt(f.decl->getBody());
    body->parent = std::move(parents.parent);
    for (const Stmt *s : f.stmts) {
      const auto *e = llvm::dyn_cast<Expr>(s);
      const Expr *addressed = e == nullptr ? nullptr : AddressedBy(e);
      if (addressed != nullptr) {
        body->addressed.insert(NamedVariable(addressed));
      }
    }
    FindLiveOperands(*body);
  }
  return *body;
}

EndValue Runner::ConstantValue(const Expr *absl_nonnull e,
                               const ASTContext &context) {
  auto [it, is_new] = constants_.try_emplace(e);
  if (is_new && !e->isGLValue()) {
    if (IsScalarNumber(e->getType())) {
      if (std::optional<int64_t> constant = ConstantOf(e, context)) {
        it->second = Number(*constant != 0);
      }
    } else if (e->getType()->isPointerType() && IsNullExpr(e, context)) {
      it->second = {.kind = Kind::kNull};
    }
  }
  return it->second;
}

// Whether `e` is a `void *` of no struct and no local: what it is, Walk::Load
// says.
bool LoadsVoid(const Expr &e) {
  const VarDecl *variable = NamedVariable(&e);
  return e.isGLValue() && !e.getType().isNull() && IsVoidPtrType(e.getType()) &&
         !llvm::isa<MemberExpr>(e) &&
         (variable == nullptr || !variable->hasLocalStorage());
}

// Whether `e` is a cast that Walk::ComputeCast refuses on a path.
bool IsHiding(const Expr &e) {
  const auto *cast = llvm::dyn_cast<CastExpr>(&e);
  return cast != nullptr && HidesVoid(*cast);
}

bool Runner::Touches(const FuseFunction &f) {
  auto known = touches_.find(&f);
  if (known != touches_.end()) {
    return known->second;
  }
  auto needs_path = [&](const Stmt *absl_nonnull s) {
    const auto *e = llvm::dyn_cast<Expr>(s);
    return e != nullptr && (IsFollowed(e->getType()) || LoadsVoid(*e) || IsHiding(*e));
  };
  bool touches = absl::c_any_of(f.stmts, needs_path);
  const FuseProgram &home = ours_.Ours(f.decl) == nullptr ? outside_ : ours_;
  touches = touches ||
            absl::c_any_of(home.LedToBy(f), [&](const FuseFunction *absl_nonnull
                                                    led) {
              return led != &f && absl::c_any_of(led->stmts, needs_path);
            });
  touches_[&f] = touches;
  return touches;
}

const EndRun &Runner::RunOf(EndCall call, std::optional<size_t> caller) {
  std::string key =
      absl::StrCat(absl::Hex(reinterpret_cast<uintptr_t>(call.f)), " ",
                   KeyOf(call.heap));
  for (const EndValue &arg : call.args) {
    absl::StrAppend(&key, " ", KeyOf(arg));
  }
  auto [it, is_new] = run_of_.try_emplace(std::move(key), runs_.size());
  size_t id = it->second;
  if (is_new) {
    ran_.insert(call.f);
    runs_.push_back({.call = std::move(call), .queued = true});
    if (caller.has_value()) {
      runs_[id].called_by =
          absl::StrCat(", called by ", NameOf(runs_[*caller].call.f->decl),
                       runs_[*caller].called_by);
    }
    work_.push_back(id);
  }
  if (caller.has_value()) {
    runs_[id].callers.insert(*caller);
  }
  return runs_[id];
}

void Runner::Drain() {
  while (!work_.empty()) {
    size_t id = work_.back();
    work_.pop_back();
    runs_[id].queued = false;
    absl::btree_map<std::string, EndOutcome> outcomes =
        Walk(*this, id, runs_[id]).Outcomes();
    size_t before = runs_[id].outcomes.size();
    runs_[id].outcomes.merge(outcomes);
    if (runs_[id].outcomes.size() == before) {
      continue;
    }
    for (size_t caller : runs_[id].callers) {
      if (!runs_[caller].queued) {
        runs_[caller].queued = true;
        work_.push_back(caller);
      }
    }
  }
}

// What the initializer of `variable` names.
std::vector<const DeclRefExpr *> NamesIn(const VarDecl &variable) {
  std::vector<const DeclRefExpr *> names;
  if (const Expr *e = variable.getAnyInitializer()) {
    Statements init;
    init.TraverseStmt(const_cast<Expr *>(e));
    for (const Stmt *s : init.all) {
      if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(s)) {
        names.push_back(ref);
      }
    }
  }
  return names;
}

// `decl`, a function or a table of them, may be called by who is not read.
void Runner::AddRoot(const clang::Decl *absl_nonnull decl) {
  std::vector<const clang::Decl *> work = {decl};
  while (!work.empty()) {
    const clang::Decl *each = work.back();
    work.pop_back();
    if (!roots_.insert(each).second) {
      continue;
    }
    if (const auto *f = llvm::dyn_cast<FunctionDecl>(each)) {
      if (const FuseFunction *found = ours_.Ours(f);
          found != nullptr && !IsOfTrace(*found) && Touches(*found)) {
        RunOf({.f = found}, std::nullopt);
      }
    } else if (const auto *table = llvm::dyn_cast<VarDecl>(each)) {
      for (const DeclRefExpr *ref : NamesIn(*table)) {
        work.push_back(ref->getDecl()->getCanonicalDecl());
      }
    }
  }
}

// `decl` is run with arguments that `end` is called of, and so that nobody has
// any more but it.
void Runner::AddEnd(const FunctionDecl *absl_nonnull decl) {
  const FuseFunction *f = Find(decl);
  if (!ends_.insert(f).second || f == nullptr || !Touches(*f)) {
    return;
  }
  EndCall call{.f = f};
  call.args.resize(f->decl->getNumParams());
  for (unsigned i = 0; i < f->decl->getNumParams(); ++i) {
    QualType type = f->decl->getParamDecl(i)->getType();
    if (IsFuseArgsPointer(type)) {
      call.args[i] = {.kind = Kind::kObject,
                      .object = static_cast<int>(call.heap.size())};
      call.heap.push_back({.record = RecordNameOf(type), .ending = true});
    }
  }
  RunOf(std::move(call), std::nullopt);
}

// Whether `f` itself attaches the fuse_args it is given to a request.
bool Runner::SendsItself(const FuseFunction &f) const {
  return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    if (const auto *assign = llvm::dyn_cast<BinaryOperator>(s)) {
      return assign->getOpcode() == clang::BO_Assign &&
             NameOfLvalue(assign->getLHS()) == kArgsOfRequest;
    }
    const FuseFunction *callee = ours_.Ours(CalleeOf(s));
    return callee != nullptr &&
           absl::c_any_of(callee->decl->parameters(),
                          [](const clang::ParmVarDecl *absl_nonnull p) {
                            return p->getType()->isPointerType() &&
                                   IsRecord(p->getType()->getPointeeType(),
                                            "fuse_req");
                          }) &&
           absl::c_any_of(callee->decl->parameters(),
                          [](const clang::ParmVarDecl *absl_nonnull p) {
                            return IsFuseArgsPointer(p->getType());
                          });
  });
}

// A call that gives `f` a fuse_args with an `end`; nothing if it sends none.
std::optional<EndCall> Runner::SendingCall(const FuseFunction &f) {
  EndCall call{.f = &f};
  call.args.resize(f.decl->getNumParams());
  for (unsigned i = 0; i < f.decl->getNumParams(); ++i) {
    QualType type = f.decl->getParamDecl(i)->getType();
    if (type->isPointerType() && IsRecord(type->getPointeeType(), "fuse_req")) {
      return std::nullopt;
    }
    if (IsFuseArgsPointer(type)) {
      call.args[i] = {.kind = Kind::kObject, .object = 0};
      call.heap = {{.record = RecordNameOf(type),
                    .end_set = true,
                    .flight = Flight::kHome,
                    .fresh = true,
                    .others = false}};
    }
  }
  if (call.heap.empty() || f.decl->isInlined() ||
      (!f.decl->isExternallyVisible() && !SendsItself(f))) {
    return std::nullopt;
  }
  return call;
}

// Gives each function that sends the fuse_args it is given some with an `end`.
void Runner::RunSenders() {
  for (const auto &f : ours_.functions()) {
    std::optional<EndCall> call = SendingCall(*f);
    if (!call.has_value()) {
      continue;
    }
    sending_.insert(f.get());
    const EndRun &run = RunOf(*std::move(call), std::nullopt);
    Drain();
    for (const auto &[key, outcome] : run.outcomes) {
      if (outcome.heap[0].flight >= Flight::kMaybe) {
        result_.senders[f->where] |= !outcome.result.Is(Kind::kZero);
      }
    }
  }
}

void Runner::AddExported(const VarDecl &variable) {
  for (const DeclRefExpr *ref : NamesIn(variable)) {
    const FuseFunction *f = NamedBy(ref);
    if (f != nullptr && !sending_.contains(f)) {
      AddRoot(f->decl->getCanonicalDecl());
    }
  }
}

// The function of fs/fuse that `s` names; null for none.
const FuseFunction *absl_nullable Runner::NamedBy(
    const Stmt *absl_nonnull s) const {
  const auto *ref = llvm::dyn_cast<DeclRefExpr>(s);
  return ref == nullptr
             ? nullptr
             : ours_.Ours(llvm::dyn_cast<FunctionDecl>(ref->getDecl()));
}

// The functions that may run: all, but for one that only its unit can name, and
// that nothing there does, neither one of `named` nor one that may run.
std::vector<const FuseFunction *> Runner::LiveWith(
    const absl::flat_hash_set<const FuseFunction *> &named) const {
  absl::flat_hash_set<const FuseFunction *> live;
  std::vector<const FuseFunction *> work;
  auto add = [&](const FuseFunction *absl_nullable f) {
    if (f != nullptr && live.insert(f).second) {
      work.push_back(f);
    }
  };
  for (const auto &f : ours_.functions()) {
    if (f->decl->isExternallyVisible() || f->decl->hasAttr<clang::UsedAttr>() ||
        named.contains(f.get())) {
      add(f.get());
    }
  }
  while (!work.empty()) {
    const FuseFunction *f = work.back();
    work.pop_back();
    for (const Stmt *s : f->stmts) {
      add(NamedBy(s));
      absl::c_for_each(CleanupsOf(*s),
                       [&](const FunctionDecl *absl_nonnull cleanup) {
                         add(ours_.Ours(cleanup));
                       });
    }
  }
  std::vector<const FuseFunction *> all;
  for (const auto &f : ours_.functions()) {
    if (live.contains(f.get())) {
      all.push_back(f.get());
    }
  }
  return all;
}

// What `f` names, but for what it calls by it.
std::vector<const DeclRefExpr *> Runner::AddressesIn(const FuseFunction &f) {
  absl::flat_hash_set<const Stmt *> callees;
  for (const Stmt *s : f.stmts) {
    if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
      callees.insert(call->getCallee()->IgnoreParenImpCasts());
    }
  }
  std::vector<const DeclRefExpr *> addresses;
  for (const Stmt *s : f.stmts) {
    if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(s);
        ref != nullptr && !callees.contains(ref)) {
      addresses.push_back(ref);
    }
  }
  return addresses;
}

// The functions that globals name; each that may be called from there is a root.
Runner::Functions Runner::RootsOfVariables() {
  Functions named;
  for (const VarDecl *variable : ours_.variables()) {
    if (IsDiscardedGlobal(variable)) {
      // EXPORT_SYMBOL: a module may call it. What it gives one that sends is
      // what RunSenders gave (end_once.md).
      AddExported(*variable);
      continue;
    }
    // One that is const is only called through where it is named.
    if (!variable->getType().isConstQualified() ||
        variable->isExternallyVisible()) {
      AddRoot(variable);
    }
    for (const DeclRefExpr *ref : NamesIn(*variable)) {
      named.insert(NamedBy(ref));
    }
  }
  named.erase(nullptr);
  return named;
}

// Adds to `named` what `f`, which may run, gives the address of.
void Runner::RootsOfFunction(const FuseFunction &f, Functions &named) {
  // One that is not run may still give an address to who calls it.
  bool is_run = IsOfTrace(f) || Touches(f);
  for (const Stmt *s : f.stmts) {
    // No path runs it where the variable goes out of scope.
    for (const FunctionDecl *cleanup : CleanupsOf(*s)) {
      AddRoot(cleanup->getCanonicalDecl());
    }
  }
  for (const DeclRefExpr *ref : AddressesIn(f)) {
    if (const FuseFunction *to = NamedBy(ref)) {
      named.insert(to);
    }
    if (!is_run) {
      AddRoot(ref->getDecl()->getCanonicalDecl());
    }
  }
}

// Each function whose address goes where it may be called from is a root; and
// so is, last, each that nothing here calls.
void Runner::FindRoots() {
  Functions named = RootsOfVariables();
  Functions called;
  for (const FuseFunction *f : LiveWith(named)) {
    for (const Stmt *s : f->stmts) {
      called.insert(ours_.Ours(CalleeOf(s)));
    }
    RootsOfFunction(*f, named);
  }
  Drain();
  // One that is named is first run as the paths call it that lead there.
  Functions later = named;
  later.insert(called.begin(), called.end());
  for (const Functions &wait : {later, called, named, Functions{}}) {
    RunOthers(named, wait);
  }
}

// Runs each function that may run and did not, but for those of `wait`.
void Runner::RunOthers(const Functions &named, const Functions &wait) {
  for (const FuseFunction *f : LiveWith(named)) {
    if (!ran_.contains(f) && !wait.contains(f) && !IsOfTrace(*f) &&
        Touches(*f)) {
      RunOf({.f = f}, std::nullopt);
      Drain();
    }
  }
}

EndRuns Runner::Run() {
  RunSenders();
  FindRoots();
  return std::move(result_);
}

}  // namespace

EndRuns RunEnds(const FuseProgram &ours, const FuseProgram &outside,
                const TrackedTypes &types,
                const absl::btree_set<std::string> &counted, int64_t finished,
                const absl::flat_hash_set<const CallExpr *> &error_calls,
                const UnprovedFacts &unproved,
                const absl::btree_set<std::string> &overlapped) {
  bool is_steady = IsSteadyByItsUses(ours);
  // A flag that one run finds to be set in arguments that others have is not
  // relied on in the next.
  absl::btree_set<std::string> set_for_others = overlapped;
  for (;;) {
    Runner runner(ours, outside, types, counted, finished, error_calls,
                  unproved, is_steady, set_for_others);
    EndRuns runs = runner.Run();
    size_t before = set_for_others.size();
    set_for_others.insert(runner.found_set().begin(), runner.found_set().end());
    if (set_for_others.size() == before) {
      return runs;
    }
  }
}

}  // namespace dcfs
