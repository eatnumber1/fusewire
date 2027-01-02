// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/references.h"

#include <algorithm>
#include <array>
#include <climits>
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
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/counted_code.h"
#include "kernel/extract/kernel_functions.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/opened_files.h"
#include "kernel/extract/outside_slots.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_runner.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"
#include "kernel/extract/waited_sends.h"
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
  return absl::c_any_of(s.bases,
                        [](const auto &b) { return State::IsLeft(b.second); });
}

// Whether the path that ends in `s`, and returns `v`, leaves a reference with
// nobody. An object in a file is the VFS's where `open` returns 0.
bool Leaves(const State &s, const Val &v) {
  return s.gave || (s.filed && s.Truth(v) != false) || HasReference(s);
}

// The memory `b` was given to one that could not send it: it is who gave it's
// again, with the reference that may be in it.
void TakeBack(Base &b) {
  b.given = false;
  b.holds = !b.allocated || b.may_hold;
}

// Whether `v` is memory with a reference that nobody else has.
bool IsHolding(const State &s, const Val &v) {
  return v.kind == Kind::kPointer && s.bases.at(v.base).holds;
}

// The requests that `f` is given by `arguments`.
std::vector<Val> RequestsIn(const FunctionDecl &f,
                            const std::vector<Val> &arguments) {
  std::vector<Val> found;
  for (unsigned i = 0; i < f.getNumParams(); ++i) {
    if (IsRecord(f.getParamDecl(i)->getType(), "fuse_args")) {
      found.push_back(arguments[i]);
    }
  }
  return found;
}

// Whether somebody keeps `object`, which has the count.
bool IsKept(const Base &object) {
  return object.kept || !object.held_by.empty() ||
         object.first + object.taken > 0;
}

// Whether `a` and `b` are known to be one object.
bool IsSame(const State &s, int a, int b) {
  int file = s.bases.at(a).of_file;
  return a == b || (file >= 0 && file == s.bases.at(b).of_file);
}

// The objects whose handle `b` is, or has in it.
std::vector<int> HandlesOf(const Base &b) {
  std::vector<int> all = b.handles;
  if (b.handle_of >= 0) {
    all.push_back(b.handle_of);
  }
  return all;
}

// Whether `memory` has a reference to `object`.
bool IsHeldBy(const State &s, int object, int memory) {
  return absl::c_any_of(s.bases, [&](const auto &b) {
    return absl::c_linear_search(b.second.held_by, memory) &&
           IsSame(s, b.first, object);
  });
}

// Other memory may have `v` from here on, and by it each variable that it leads
// to.
void SendAway(State &s, const Val &v) {
  for (int base : s.LocalsFrom(v)) {
    s.bases.at(base).away = true;
  }
}

// The objects whose handle may be in the request in `memory`. One that is in
// other memory with a reference of its own is of another request, and so is one
// in a variable that no memory leads to.
absl::btree_set<int> HandlesFor(const State &s, int memory) {
  absl::btree_set<int> locals;
  for (const auto &[id, b] : s.bases) {
    if (b.away) {
      locals.merge(s.LocalsFrom(Val::At(id, 0)));
    }
  }
  absl::btree_set<int> found;
  for (const auto &[id, b] : s.bases) {
    for (int object : b.handles) {
      if (id == memory ||
          (s.IsLocal(id) ? locals.contains(id) : !IsHeldBy(s, object, id))) {
        found.insert(object);
      }
    }
  }
  return found;
}

// The objects whose handle is in what this path leads to.
absl::btree_set<int> HandlesIn(const State &s) {
  absl::btree_set<int> found;
  for (const auto &[id, b] : s.bases) {
    absl::c_copy(HandlesOf(b), std::inserter(found, found.end()));
  }
  return found;
}

// The memory `b` is somebody else's, with the reference in it: that keeps no
// object for this path.
void Unkeep(State &s, int memory) {
  for (auto &[id, b] : s.bases) {
    std::erase(b.held_by, memory);
  }
  s.bases.at(memory).handles.clear();
}

// Whether `file`, where it is known, is opened from here on.
void SetOpened(State &s, const Val &file, bool opened) {
  if (file.kind == Kind::kPointer) {
    s.bases.at(file.base).opened = opened;
  }
}

// Whether `field`, at `cell`, may hold a reference that who frees the memory
// may drop: one that was not yet dropped, in memory that others have.
bool MayHoldAt(const State &s, PathCell cell, std::string_view field) {
  return !field.empty() && !s.IsLocal(cell.first) &&
         absl::c_none_of(s.unfreed,
                         [&](const PathDebt &d) { return d.cell == cell; });
}

class Follower : private PathRunner {
 public:
  // `opened` is FMODE_OPENED.
  Follower(const FuseProgram &prog, CountedCode code, int64_t opened,
           int max_steps)
      : PathRunner(max_steps, /*counts=*/false),
        prog_(prog),
        code_(std::move(code)),
        opened_(opened),
        unwaited_(SendsUnwaited(prog)) {}
  References Follow();

 private:
  // What a function does when nothing is known of what it is given.
  struct Status {
    bool alone = false;  // each reference it drops, it took itself
    bool gave = false;   // it leaves one with its caller
    // It leaves a handle with its caller, or sends a request that it was given.
    bool hands = false;
    absl::btree_set<std::string> refused = {};
  };
  // Says what is known of what a function is given.
  using Known = absl::FunctionRef<void(State &, const std::vector<Val> &)>;

  void Refuse(std::string_view why) override {
    refusals_->insert(absl::StrCat(code_.WhereOf(running_.back()), ": ", why));
  }
  // Once it is known that it is not alone there is no more to learn: what this
  // leads to is run again by who follows it (Report).
  bool Refused() const override { return !refusals_->empty(); }
  std::string WhereOf(const FunctionDecl *absl_nonnull f) const override {
    return code_.WhereOf(f);
  }

  const Status &StatusOf(const FunctionDecl *absl_nonnull f);
  Status Alone(const FunctionDecl *absl_nonnull f, Known known);
  // Whether `f` may only be called by who is followed.
  bool IsHeld(const FunctionDecl *absl_nullable f);
  bool IsHeld(const Val &v);
  bool IsCarried(const State &s, const Val &v);
  bool Carries(const State &s, const Val &v);
  void Escape(const Val &v) override;

  Val Load(State &s, const Val &address,
           const Expr *absl_nonnull lvalue) override;
  // What `lvalue`, which is in `cell`, has.
  Val LoadCell(State &s, PathCell cell, const Expr *absl_nonnull lvalue);
  std::optional<Val> LoadKnown(State &s, int from, std::string_view field);
  void LoadRecord(const State &s, const Val &address,
                  const Expr *absl_nonnull lvalue);
  void KeepLoaded(const State &s, PathCell cell, std::string_view field,
                  Base &loaded);
  void StoreHandle(State &s, int memory, const Val &v);
  void CheckSent(const State &s, const CallExpr &call,
                 const std::vector<Val> &arguments);
  void CheckUnwaited(const State &s, const CallExpr &call,
                     const FunctionDecl *absl_nullable callee,
                     const std::vector<Val> &arguments);
  void CheckSentAlone(const State &s, int request,
                      const absl::btree_set<int> &handles);
  void LoadSent(State &s, PathCell cell,
                const clang::FieldDecl *absl_nonnull field, Base &loaded);
  void Store(State &s, const Val &address, Val v,
             const Expr *absl_nonnull lvalue) override;
  void StoreInMemory(State &s, const Val &address, const Val &v,
                     const Expr &lvalue);
  void StoreInFile(State &s, const Val &v);
  void StoreSent(State &s, int object, const Val &v);
  void StoreEnd(Base &in, const Val &v, const Expr *absl_nonnull lvalue,
                bool within);
  void Hold(State &s, PathCell cell, const Val &v, const std::string &name);
  void Assigning(State &s, const clang::BinaryOperator *absl_nonnull e,
                 const Val &v) override {
    if (code_.GivesFile(e)) {
      StoreInFile(s, v);
    }
  }
  void Initialised(State &s, PathCell cell, const Val &v,
                   const std::string &name) override {
    StoreHandle(s, cell.first, v);
    Hold(s, cell, v, name);
  }
  Val Computed(State &s, const clang::BinaryOperator *absl_nonnull e,
               const Val &v, const Val &left, const Val &right) override;
  void Change(State &s, int sent, bool fills);
  void Settle(State &s);
  void GiveAway(Base &b);
  void GiveStored(State &s, int in, const Val &v, bool pointer);
  bool LeavesSome(const State &s, const FunctionDecl *absl_nonnull body,
                  const std::vector<Val> &kept);

  Outcomes Call(State s, const CallExpr *absl_nonnull e) override;
  void Assembly(State &s, const std::vector<Val> &given) override {
    if (absl::c_any_of(given, [&](const Val &v) {
          return Carries(s, v) || IsHolding(s, v);
        })) {
      Refuse("it gives a reference to assembly");
    }
    CallOther(s, given, given);
  }
  void Cleanup(State &s, const clang::VarDecl & /*var*/) override {
    CallOther(s, {}, {});
  }
  std::optional<Outcomes> CallKnown(State &s, const FunctionDecl &callee,
                                    const CallExpr *absl_nonnull e,
                                    const std::vector<Val> &arguments);
  Outcomes CallCount(State s, std::string_view name, Val object,
                     const clang::MemberExpr *absl_nonnull count,
                     const CallExpr *absl_nonnull e);
  Outcomes FinishOpen(State s, const std::vector<Val> &arguments);
  Outcomes CallSend(State s, const FunctionDecl &callee,
                    const std::vector<Val> &arguments);
  void TakeFromList(State &s, const std::vector<Val> &arguments,
                    const Expr *absl_nonnull entry);
  Outcomes Drop(State s, int object);
  Val CallOther(State &s, const std::vector<Val> &arguments,
                const std::vector<Val> &kept);
  void Free(State &s, const Val &v, const Expr *absl_nonnull given);
  void FreeHolders(State &s, const Val &v, const Expr *absl_nonnull freed);

  void CheckEnds();
  void CheckFiles();
  void CheckFile(const VarDecl *absl_nonnull operations);
  void CheckMaker(const FunctionDecl *absl_nonnull f);
  void Report();
  absl::flat_hash_set<const FunctionDecl *> LedTo();
  void RefuseAs(const Status &status) {
    refused_.insert(status.refused.begin(), status.refused.end());
  }

  const FuseProgram &prog_;
  CountedCode code_;
  int64_t opened_;
  // Who is given a request and sends it, and does not wait for it.
  absl::flat_hash_set<const FunctionDecl *> unwaited_;
  absl::btree_set<std::string> demanded_;  // the holders that were found
  absl::flat_hash_map<const FunctionDecl *, std::unique_ptr<Status>> statuses_;
  absl::flat_hash_set<const FunctionDecl *> escaped_;
  absl::btree_set<std::string> refused_;
  // Those that end a request whose memory has a reference.
  absl::flat_hash_set<const FunctionDecl *> ends_;

  // Of the function whose Status is found.
  absl::btree_set<std::string> *absl_nullable refusals_ = nullptr;
  bool hands_ = false;
};

// The functions below call one another: a function is run where another calls
// it. None is run in itself (Run), so they go as deep as fs/fuse's calls do.
// NOLINTBEGIN(misc-no-recursion): the comment above.

// --- Who must be followed.

bool Follower::IsHeld(const FunctionDecl *absl_nullable f) {
  const FunctionDecl *known = f;
  return code_.IsFollowed(known) && !StatusOf(known).alone;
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
  return IsHeld(v) ||
         (v.kind == Kind::kPointer && State::IsLeft(s.bases.at(v.base)));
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

constexpr auto kOpeners =
    std::to_array<std::string_view>({"atomic_open", "tmpfile"});

// Whether the VFS calls `entry`, of a table of inodes, with a file that it
// opens there.
bool OpensFile(const VarDecl *absl_nonnull table, const TableEntry &entry) {
  return IsRecord(table->getType(), "inode_operations") &&
         absl::c_linear_search(kOpeners, entry.field);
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
    if (!(files && entry.field == "release") && !OpensFile(var, entry) &&
        IsHeld(f)) {
      escaped_.insert(f);
    }
  }
}

// --- Who has a handle while it is used.

// Where `v` is a handle, it is in `memory` from here on.
void Follower::StoreHandle(State &s, int memory, const Val &v) {
  int object = v.kind == Kind::kPointer ? s.bases.at(v.base).handle_of : -1;
  if (object < 0) {
    return;
  }
  hands_ = hands_ || !s.IsLocal(memory);
  std::vector<int> &in = s.bases.at(memory).handles;
  std::erase(in, object);
  in.insert(absl::c_lower_bound(in, object), object);
}

// Who keeps what `field`, in `cell`, points to.
void Follower::KeepLoaded(const State &s, PathCell cell, std::string_view field,
                          Base &loaded) {
  const Base &in = s.bases.at(cell.first);
  if (field == kPrivateData) {
    loaded.kept = true;
    loaded.of_file = cell.first;
    loaded.of_kiocb = in.of_kiocb;
  } else if (loaded.from.has_value() && code_.IsHolder(field) && !in.given) {
    loaded.held_by = {cell.first};
  }
  loaded.of_kiocb = loaded.of_kiocb || field == "kiocb.ki_filp";
}

// Whether `e` is a request, or the arguments of one.
bool IsRequest(const Expr *absl_nonnull e) {
  clang::QualType type = e->IgnoreParenImpCasts()->getType();
  return IsRecord(type, "fuse_args") || IsRecord(type, "fuse_req");
}

// Where `call` gives a request to who may send it: each handle that may be in
// it is of an object that is kept until the request ended, as who sends it
// waits for it, or is asked for more by CheckUnwaited.
void Follower::CheckSent(const State &s, const CallExpr &call,
                         const std::vector<Val> &arguments) {
  bool gives = false;
  for (unsigned i = 0; i < arguments.size(); ++i) {
    const Val &v = arguments[i];
    gives =
        gives || (IsRequest(call.getArg(i)) &&
                  (v.kind != Kind::kPointer || s.bases.at(v.base).sent_by < 0));
  }
  if (!gives) {
    return;
  }
  for (int object : HandlesIn(s)) {
    if (!IsKept(s.bases.at(object))) {
      Refuse(
          "it sends a request after the object whose handle it read was "
          "dropped");
    }
  }
}

// The same where `callee`, null when it is not known, does not wait for the
// request, or is one whose source is not here and that may keep it.
void Follower::CheckUnwaited(const State &s, const CallExpr &call,
                             const FunctionDecl *absl_nullable callee,
                             const std::vector<Val> &arguments) {
  const FunctionDecl *body = code_.Defined(callee);
  for (unsigned i = 0; i < arguments.size(); ++i) {
    const Val &v = arguments[i];
    if (v.kind != Kind::kPointer || !IsRequest(call.getArg(i)) ||
        s.bases.at(v.base).sent_by >= 0 ||
        !(body == nullptr ? code_.MayKeep(callee, i)
                          : unwaited_.contains(body))) {
      continue;
    }
    State sent = s;
    Settle(sent);
    SendAway(sent, v);
    CheckSentAlone(sent, v.base, HandlesFor(sent, v.base));
  }
}

// The same of one with `handles` that nobody waits for, in `request`: that
// memory has to hold a reference to the object, which its `end` drops.
void Follower::CheckSentAlone(const State &s, int request,
                              const absl::btree_set<int> &handles) {
  for (int object : handles) {
    // The VFS keeps the file of a kiocb until that is complete (G8).
    if (!IsHeldBy(s, object, request) && !s.bases.at(object).of_kiocb) {
      Refuse(
          "it sends a request with a handle and does not wait, and its memory "
          "has no reference to the object");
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
  if (MayHold(lvalue->getType(), "fuse_file") ||
      (address.base >= 0 && !s.bases.at(address.base).handles.empty())) {
    Refuse(absl::StrCat("`", SourceText(*lvalue, Context()),
                        "` copies a struct with a handle in it"));
  }
  if (Carries(s, address)) {
    Refuse(absl::StrCat("`", SourceText(*lvalue, Context()),
                        "` copies a struct with a reference in it"));
  }
}

// Whether `lvalue` is a number in a struct: of one, only whether it is 0 is
// kept, as there would be too many paths with each number.
bool IsCounter(const Expr *absl_nonnull lvalue) {
  return MemberOf(lvalue) != nullptr &&
         lvalue->getType()->isIntegralOrEnumerationType();
}

// Whether what is known of some memory has some of the `bits` bits in `cell`.
bool HasSomeOf(const State &s, PathCell cell, int64_t bits) {
  return absl::c_any_of(s.CellsOf(cell.first), [&](const auto &one) {
    return RangeOf(one.first.second, s.widths.at(one.first))
        .Meets(RangeOf(cell.second, bits));
  });
}

Val Follower::Load(State &s, const Val &address,
                   const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kStatic) {
    return LoadStatic(address);
  }
  if (lvalue->getType()->isRecordType()) {
    LoadRecord(s, address, lvalue);
    return {};
  }
  if (address.kind == Kind::kPointer) {
    return LoadCell(s, {address.base, address.n}, lvalue);
  }
  std::string field = NameOfLvalue(lvalue);
  if (field == code_.sent()) {
    Refuse(absl::StrCat("it loads ", field, " of memory that is not followed"));
  }
  if (field == kHandle) {
    Refuse("it reads the handle of an object that is not followed");
  }
  return {};
}

// What `field` of `from` is loaded as, where that is its own matter: how a file
// is opened, and a handle.
std::optional<Val> Follower::LoadKnown(State &s, int from,
                                       std::string_view field) {
  if (field == "file.f_mode") {
    return s.New({.opened = s.bases.at(from).opened});
  }
  if (field != kHandle) {
    return std::nullopt;
  }
  if (!IsKept(s.bases.at(from))) {
    Refuse("it reads the handle of an object that nobody keeps");
  }
  return s.New({.handle_of = from});
}

Val Follower::LoadCell(State &s, PathCell cell,
                       const Expr *absl_nonnull lvalue) {
  std::string field = NameOfLvalue(lvalue);
  if (std::optional<Val> known = LoadKnown(s, cell.first, field)) {
    return *known;
  }
  bool sent = field == code_.sent();
  int64_t width = WidthOf(lvalue, Context());
  std::optional<Val> held = s.Held(cell, width);
  if (held.has_value() && s.cells.contains(cell) && held->kind != Kind::kAny) {
    return *held;
  }
  Base loaded;
  if (const clang::MemberExpr *member = MemberOf(lvalue);
      sent && member != nullptr) {
    LoadSent(s, cell, FieldOf(member), loaded);
  }
  if ((held.has_value() && held->IsZero()) ||
      (sent && s.bases.at(cell.first).empty)) {
    return Val::Int(0);
  }
  bool local = s.IsLocal(cell.first);
  bool object = code_.IsObject(lvalue->getType());
  if (object && MayHoldAt(s, cell, field)) {
    loaded.from = cell;
    loaded.field = field;
  }
  KeepLoaded(s, cell, field, loaded);
  Val v = s.New(std::move(loaded));
  // Of memory, what a list leads to has no end.
  if (((local && !IsCounter(lvalue)) || object || sent) &&
      !HasSomeOf(s, cell, width)) {
    s.Put(cell, width, v);
  }
  return v;
}

// Whether a file is opened, where `e` asks that.
Val Follower::Computed(State &s, const clang::BinaryOperator *absl_nonnull e,
                       const Val &v, const Val &left, const Val & /*right*/) {
  if (ModeAskedBy(*e, Context()) != opened_ || left.kind != Kind::kPointer) {
    return v;
  }
  std::optional<bool> opened = s.bases.at(left.base).opened;
  if (!opened.has_value()) {
    return v;
  }
  return *opened ? Val::NonZero() : Val::Int(0);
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

// `v` is stored in the memory `in`, by a `pointer` or not: who has that memory
// has the reference in what is stored.
void Follower::GiveStored(State &s, int in, const Val &v, bool pointer) {
  if (v.base != in && pointer) {
    const std::vector<int> &handles = s.bases.at(v.base).handles;
    CheckSentAlone(s, v.base, {handles.begin(), handles.end()});
  }
  if (const Base &b = s.bases.at(v.base); b.allocated || b.holds || b.lent) {
    Unkeep(s, v.base);
  }
  GiveAway(s.bases.at(v.base));
}

// What a store of `v` in memory that others may have comes to, but for that
// memory.
void Follower::StoreInMemory(State &s, const Val &address, const Val &v,
                             const Expr &lvalue) {
  std::string name = NameOfLvalue(&lvalue);
  Escape(v);
  SendAway(s, v);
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
  if (v.kind == Kind::kPointer && v.base != address.base &&
      absl::c_any_of(s.stored, [&](const PathDebt &d) {
        return d.cell.first == v.base;
      })) {
    Settle(s);
  }
  if (const Base &in = s.bases.at(address.base);
      v.kind == Kind::kPointer && (!in.allocated || in.given)) {
    GiveStored(s, address.base, v, lvalue.getType()->isPointerType());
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
    s.bases.at(cell.first).may_hold = s.bases.at(cell.first).allocated;
    s.stored.push_back({.cell = cell,
                        .object = v.kind == Kind::kPointer ? v.base : -1,
                        .field = name});
  }
}

// Puts `v` where `lvalue` is, at `address`, which is known or is somewhere in
// what is known.
void Keep(State &s, const Val &address, const Val &v,
          const Expr *absl_nonnull lvalue, const clang::ASTContext &context) {
  if (address.kind == Kind::kWithin) {
    s.Lose(address.base);
    s.bases.at(address.base).zeroed = false;
  } else {
    PathCell cell = {address.base, address.n};
    int64_t width = WidthOf(lvalue, context);
    bool counter = IsCounter(lvalue);
    std::optional<bool> truth = s.Truth(v);
    if (lvalue->getType()->isRecordType() || (counter && !truth.has_value())) {
      s.Lose(cell, width);
    } else {
      s.Put(cell, width, counter && truth.value_or(false) ? Val::NonZero() : v);
    }
  }
  // Where memory was not zeroed, what is lost is as what never was known.
  if (Base &in = s.bases.at(address.base); !in.zeroed) {
    in.lost.clear();
  }
}

void Follower::Store(State &s, const Val &address, Val v,
                     const Expr *absl_nonnull lvalue) {
  std::string name = NameOfLvalue(lvalue);
  if (address.kind != Kind::kPointer &&
      (code_.IsHolder(name) || name == code_.sent() || name == kEndField)) {
    Refuse(
        absl::StrCat("it stores in ", name, " of memory that is not followed"));
  }
  bool within = address.kind == Kind::kWithin;
  if (address.kind != Kind::kPointer && !within) {
    Escape(v);
    SendAway(s, v);
    if (Carries(s, v)) {
      Refuse("it stores what leads to a reference away");
    }
    if (v.kind == Kind::kPointer && s.bases.at(v.base).handle_of >= 0) {
      Refuse("it stores a handle in memory that is not followed");
    }
    s.DropShared();
    return;
  }
  if (v.kind == Kind::kAny) {
    v = s.New();
  }
  if (!s.IsLocal(address.base)) {
    StoreInMemory(s, address, v, *lvalue);
  }
  StoreHandle(s, address.base, v);
  if (within) {
    SendAway(s, v);
  }
  Keep(s, address, v, lvalue, Context());
  StoreEnd(s.bases.at(address.base), v, lvalue, within);
  if (within || lvalue->getType()->isRecordType()) {
    return;
  }
  Hold(s, {address.base, address.n}, v, name);
}

// `v` is stored where `lvalue` is, in `in`, and only known to be somewhere
// `within` it: where that may be what ends a request, it is said from here on.
void Follower::StoreEnd(Base &in, const Val &v, const Expr *absl_nonnull lvalue,
                        bool within) {
  clang::QualType type = lvalue->getType();
  if (NameOfLvalue(lvalue) != kEndField &&
      !(type->isRecordType() && MayHold(type, "fuse_args"))) {
    return;
  }
  const FunctionDecl *end =
      v.kind == Kind::kStatic && !within
          ? code_.Defined(llvm::dyn_cast<FunctionDecl>(v.decl))
          : nullptr;
  if (in.end != nullptr && in.end != end) {
    Refuse("it says twice what ends a request");
  }
  in.end = end;
  in.other_end = end == nullptr;
}

// Somebody else has the memory `b` from here on, and the reference in it, which
// what ends its request has to drop (CheckEnds).
void Follower::GiveAway(Base &b) {
  if (b.end != nullptr && (b.holds || b.lent)) {
    ends_.insert(b.end);
  } else if ((b.holds && (b.allocated || b.other_end)) || b.lent) {
    // Of other memory of which this path said nothing, who gave it away first
    // has said it.
    Refuse(
        "it gives memory with a reference away, and has not said what ends "
        "its request");
  }
  b.given = b.allocated;
  b.holds = false;
  b.lent = false;
}

// Others may have the memory from here on: each field that holds a reference
// must have one of this path's.
void Follower::Settle(State &s) {
  for (const PathDebt &d : s.stored) {
    if (d.object >= 0 && s.bases.at(d.object).taken > 0) {
      --s.bases.at(d.object).taken;
      s.cells.erase(d.cell);
      if (d.cell.first >= 0) {
        Base &in = s.bases.at(d.cell.first);
        std::vector<int> &by = s.bases.at(d.object).held_by;
        std::erase(by, d.cell.first);
        by.insert(absl::c_lower_bound(by, d.cell.first), d.cell.first);
        in.holds = in.allocated && !in.given;
        in.lent = !in.holds;
      } else {
        s.gave = true;
      }
    } else {
      Refuse(absl::StrCat("it stores an object in ", d.field,
                          " with no reference taken for it"));
    }
  }
  s.stored.clear();
}

// --- Calls.

// Each field that holds a reference in what `freed` points to, which is at `v`,
// has to be empty, or its reference dropped.
void Follower::FreeHolders(State &s, const Val &v,
                           const Expr *absl_nonnull freed) {
  for (const auto &[field, at] :
       code_.HoldersIn(freed->IgnoreParenCasts()->getType())) {
    PathCell cell = {v.base, v.n + at};
    const Base &memory = s.bases.at(v.base);
    std::optional<Val> held = s.Held(
        cell, static_cast<int64_t>(Context().getTypeSize(Context().VoidPtrTy)));
    bool dropped = absl::c_any_of(
        s.unfreed, [&](const PathDebt &d) { return d.cell == cell; });
    bool is_empty = (held.has_value() && s.Truth(*held) == false) ||
                    (memory.allocated && !memory.may_hold);
    if (!dropped && !is_empty) {
      Refuse(absl::StrCat("it frees ", field, ", which may hold a reference"));
    }
  }
}

// Memory is freed: a reference it held was dropped by who frees it.
void Follower::Free(State &s, const Val &v, const Expr *absl_nonnull given) {
  if (v.kind != Kind::kPointer || s.IsLocal(v.base)) {
    return;
  }
  FreeHolders(s, v, given);
  if (const Base &b = s.bases.at(v.base);
      b.holds && code_.IsPartOfHolder(given->IgnoreParenCasts()->getType())) {
    Refuse("it frees memory that may hold a reference as a part of it");
  }
  s.bases.at(v.base).holds = false;
  Unkeep(s, v.base);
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
    b.kept = false;
  } else if (b.taken > 0) {
    --b.taken;
  } else if (b.from.has_value()) {
    s.unfreed.push_back({.cell = *b.from, .object = object, .field = b.field});
    std::erase(b.held_by, b.from->first);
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

// Where it returns 0 the file is opened, so that the VFS releases it and has
// its reference; and only there (opened_files.h).
Follower::Outcomes Follower::FinishOpen(State s,
                                        const std::vector<Val> &arguments) {
  CallOther(s, arguments, arguments);
  SetOpened(s, arguments[0], false);
  State opened = s;
  SetOpened(opened, arguments[0], true);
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

// A call of a function that is not followed: it may store in what it is given,
// and others may run. The addresses in `kept` it may store elsewhere.
Val Follower::CallOther(State &s, const std::vector<Val> &arguments,
                        const std::vector<Val> &kept) {
  Settle(s);
  for (const Val &v : kept) {
    SendAway(s, v);
  }
  for (int base : s.Give(arguments)) {
    GiveAway(s.bases.at(base));
    if (int by = s.bases.at(base).sent_by; by >= 0) {
      Change(s, base, /*fills=*/false);
      s.bases.at(by).filled = s.bases.at(by).ended;
    }
  }
  s.DropShared();
  return s.New();
}

// A request is sent in the background: who sends it has its memory where that
// returns 0, and only there (end_once.h).
Follower::Outcomes Follower::CallSend(State s, const FunctionDecl &callee,
                                      const std::vector<Val> &arguments) {
  CallOther(s, arguments, arguments);
  State failed = s;
  for (const Val &request : RequestsIn(callee, arguments)) {
    if (request.kind != Kind::kPointer) {
      Refuse("it sends a request that is not followed");
      return {};
    }
    hands_ = hands_ || !s.bases.at(request.base).allocated;
    if (s.bases.at(request.base).sent_by < 0) {
      CheckSentAlone(s, request.base, HandlesFor(s, request.base));
    }
    TakeBack(failed.bases.at(request.base));
    Unkeep(s, request.base);
  }
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = Val::Int(0)});
  out.push_back({.state = std::move(failed), .returned = Val::NonZero()});
  return out;
}

// An entry is taken from a list: whoever takes it has the memory that it is in,
// whose struct `entry` has to name.
void Follower::TakeFromList(State &s, const std::vector<Val> &arguments,
                            const Expr *absl_nonnull entry) {
  CallOther(s, arguments, arguments);
  const auto *address =
      llvm::dyn_cast<clang::UnaryOperator>(entry->IgnoreParenCasts());
  const clang::MemberExpr *in =
      address == nullptr ? nullptr : MemberOf(address->getSubExpr());
  while (in != nullptr && !in->isArrow()) {
    in = MemberOf(in->getBase());
  }
  bool holder =
      in != nullptr && !code_.HoldersIn(in->getBase()->getType()).empty();
  if (holder && arguments[0].kind == Kind::kPointer) {
    TakeBack(s.bases.at(arguments[0].base));
  } else if (holder || in == nullptr ||
             code_.IsPartOfHolder(in->getBase()->getType())) {
    Refuse(
        "it takes from a list what may have a reference, and is not followed");
  }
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
    State &s, const FunctionDecl &callee, const CallExpr *absl_nonnull e,
    const std::vector<Val> &arguments) {
  std::string_view name = NameOf(&callee);
  auto one = [&](Val v) {
    Outcomes out;
    out.push_back({.state = std::move(s), .returned = v});
    return out;
  };
  if (name == "__builtin_expect") {
    return one(arguments[0]);
  }
  if (name == "list_del" || name == "list_del_init") {
    TakeFromList(s, arguments, e->getArg(0));
    return one({});
  }
  if (name == kSendsInBackground) {
    return CallSend(std::move(s), callee, arguments);
  }
  if (!prog_.IsKnown(callee)) {
    return std::nullopt;
  }
  if (IsZeroedAllocation(name)) {
    return one(s.New({.zeroed = true, .allocated = true}));
  }
  if (name == "finish_open") {
    return FinishOpen(std::move(s), arguments);
  }
  if (name == "kfree") {
    Free(s, arguments[0], e->getArg(0));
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

// A function that has to do with the count was given `arguments`: only such a
// one stores an object in a holder.
void MayHold(State &s, const std::vector<Val> &arguments) {
  for (const Val &v : arguments) {
    if (v.kind == Kind::kPointer) {
      s.bases.at(v.base).may_hold = s.bases.at(v.base).allocated;
    }
  }
}

// The name of `f`, for a refusal.
std::string NameOrNot(const FunctionDecl *absl_nullable f) {
  const FunctionDecl *known = f;
  return known == nullptr ? "a function that is not known"
                          : std::string(NameOf(known));
}

// Those of `arguments` that `callee` may keep.
std::vector<Val> KeptBy(const CountedCode &code,
                        const FunctionDecl *absl_nullable callee,
                        const std::vector<Val> &arguments) {
  std::vector<Val> kept;
  for (unsigned i = 0; i < arguments.size(); ++i) {
    if (code.MayKeep(callee, i)) {
      kept.push_back(arguments[i]);
    }
  }
  return kept;
}

// Whether who is given `arguments` gets memory with a reference: also one that
// this path stored there, and by a variable that leads to it.
bool GivesHolder(State s, const std::vector<Val> &arguments) {
  return absl::c_any_of(s.Give(arguments), [&](int base) {
    return s.bases.at(base).holds ||
           (!s.IsLocal(base) &&
            absl::c_any_of(s.stored, [&](const PathDebt &d) {
              return d.cell.first == base;
            }));
  });
}

// Whether one of `arguments` leads to a variable that a handle is in.
bool LeadToHandle(const State &s, const std::vector<Val> &arguments) {
  return absl::c_any_of(arguments, [&](const Val &v) {
    return absl::c_any_of(s.LocalsFrom(v), [&](int base) {
      return !s.bases.at(base).handles.empty();
    });
  });
}

// Whether `body` may leave its caller a reference or a handle, or sends what it
// is given, or may store where a handle is: it may keep `kept`.
bool Follower::LeavesSome(const State &s, const FunctionDecl *absl_nonnull body,
                          const std::vector<Val> &kept) {
  return !code_.HoldersIn(body->getReturnType()).empty() ||
         LeadToHandle(s, kept) ||
         (code_.IsFollowed(body) &&
          (StatusOf(body).gave || StatusOf(body).hands));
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
    if (auto known = CallKnown(s, *callee, e, arguments)) {
      return *std::move(known);
    }
  }
  CheckUnwaited(s, *e, callee, arguments);
  const FunctionDecl *body = code_.Defined(callee);
  std::vector<Val> kept = KeptBy(code_, callee, arguments);
  bool carries =
      absl::c_any_of(arguments, [&](const Val &v) { return Carries(s, v); });
  bool frees = absl::c_any_of(s.unfreed, [&](const PathDebt &d) {
    return absl::c_any_of(arguments, [&](const Val &v) {
      return v.kind == Kind::kPointer && v.base == d.cell.first;
    });
  });
  bool holds = GivesHolder(s, arguments);
  if (body != nullptr && (carries || frees || holds || IsHeld(body) ||
                          LeavesSome(s, body, kept))) {
    return Run(body, arguments, std::move(s));
  }
  if (carries) {
    Refuse(absl::StrCat(
        "it gives a function or a reference that is not its own matter to ",
        NameOrNot(callee), ", whose source is not here"));
  } else if (holds) {
    Refuse(absl::StrCat("it gives memory with a reference to ",
                        NameOrNot(callee), ", whose source is not here"));
  }
  CheckSent(s, *e, arguments);
  Val returned = CallOther(s, arguments, kept);
  if (code_.IsRelevant(body)) {
    MayHold(s, arguments);
  }
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

// Runs `f`, of which nothing but what `known` says is known.
Follower::Status Follower::Alone(const FunctionDecl *absl_nonnull f,
                                 Known known) {
  Status status;
  absl::btree_set<std::string> *outer =
      std::exchange(refusals_, &status.refused);
  std::vector<const FunctionDecl *> outside = std::exchange(running_, {});
  int steps = std::exchange(steps_, 0);
  bool hands = std::exchange(hands_, false);
  State s;
  std::vector<Val> arguments(f->getNumParams());
  absl::c_generate(arguments, [&] { return s.New({.kept = true}); });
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
    if (Leaves(one.state, one.returned)) {
      Refuse("it may end with a reference that nobody has");
    }
    hands_ =
        hands_ || (one.returned.kind == Kind::kPointer &&
                   !HandlesOf(one.state.bases.at(one.returned.base)).empty());
    status.gave = status.gave || one.state.gave || one.state.filed ||
                  HasReference(one.state);
  }
  status.alone = status.refused.empty();
  status.hands = std::exchange(hands_, hands);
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
    const clang::FieldDecl *data = nullptr;
    for (const clang::FieldDecl *field :
         RecordOf(f->getParamDecl(1)->getType())->getDefinition()->fields()) {
      data = field->getName() == "private_data" ? field : data;
    }
    if (data == nullptr) {
      Refuse("a file has no private_data");
      continue;
    }
    RefuseAs(Alone(f, [&](State &s, const std::vector<Val> &arguments) {
      s.bases.at(arguments[1].base).own = true;
      s.Put({arguments[1].base, OffsetOf(data)},
            SizeOf(data->getType(), f->getASTContext()) * CHAR_BIT,
            s.New({.nonzero = true, .at = 0, .first = 1}));
    }));
  }
}

// What the VFS gives a file to that it has just made (the header).
void Follower::CheckMaker(const FunctionDecl *absl_nonnull f) {
  RefuseAs(Alone(f, [&](State &s, const std::vector<Val> &arguments) {
    for (unsigned i = 0; i < f->getNumParams(); ++i) {
      if (IsRecord(f->getParamDecl(i)->getType(), "file")) {
        s.bases.at(arguments[i].base).opened = false;
      }
    }
  }));
}

// What ends a request has its memory, and the reference in it.
void Follower::CheckEnds() {
  absl::flat_hash_set<const FunctionDecl *> checked;
  for (bool more = true; more;) {
    more = false;
    for (const FunctionDecl *f :
         absl::flat_hash_set<const FunctionDecl *>(ends_)) {
      if (checked.insert(f).second) {
        more = true;
        RefuseAs(Alone(f, [&](State &s, const std::vector<Val> &arguments) {
          for (const Val &request : RequestsIn(*f, arguments)) {
            s.bases.at(request.base).holds = true;
          }
        }));
      }
    }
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
    for (const TableEntry &entry : entries) {
      const FunctionDecl *f = code_.Defined(entry.function);
      if (OpensFile(var, entry) && IsHeld(f)) {
        CheckMaker(f);
      }
    }
  }
}

// The functions that somebody who is followed leads to, whose refusals have
// theirs, or that a table has, which Escape has said who calls.
absl::flat_hash_set<const FunctionDecl *> Follower::LedTo() {
  absl::flat_hash_set<const FunctionDecl *> led;
  std::vector<const FunctionDecl *> work;
  auto lead = [&](const FunctionDecl *absl_nullable f) {
    if (code_.IsFollowed(f) && led.insert(f).second) {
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
    refused_.merge(code_.HandlesUnfollowed());
    statuses_.clear();
    escaped_.clear();
    ends_.clear();
    for (const FunctionDecl *f : code_.functions()) {
      IsHeld(f);
    }
    CheckFiles();
    Report();
    CheckEnds();
    more = demanded_ != code_.holders();
  }
  return {.held_in = {demanded_.begin(), demanded_.end()},
          .refused = {refused_.begin(), refused_.end()}};
}

absl::btree_set<std::string> GateRefusals(
    const FuseProgram &prog, const FuseProgram &outside,
    const clang::FieldDecl *absl_nonnull count,
    std::span<clang::ASTContext *const> units) {
  std::array<RootTypeSpec, 2> roots = {{
      {.name = std::string(OwnerOf(count)),
       .track_pointers = true,
       .track_cb_tables = false},
      {.name = "file", .track_pointers = false, .track_cb_tables = false},
  }};
  TrackedTypes types = TrackedTypes::Build(units, roots);
  SyntaxGateConfig cfg;
  cfg.opaque_slots.insert("file.private_data");
  cfg.slot_types_of_others = {"file.private_data fuse_dev"};
  cfg.structs_that_tell = {"fs_parameter"};
  cfg.sized_slots = {"fuse_arg.value", "fuse_in_arg.value"};
  cfg.cleanups = {"__free_fput file"};
  cfg.allow_cb_void_params = true;
  cfg.allow_typed_external_roots = uint32_t{1} << 1;
  cfg.allow_printk_roots = uint32_t{1} << 1;
  cfg.allow_typed_field_addr_ext_calls = true;
  cfg.allow_zero_memset_roots = 0;
  cfg.allow_same_type_ternary = true;
  cfg.allow_checked_stmt_expr = true;
  cfg.allowed_external_calls = {"__builtin_expect"};
  return RunGateWithOutside(prog, outside, types, std::move(cfg)).refusals;
}

}  // namespace

References FollowReferences(const clang::FieldDecl *absl_nonnull count,
                            std::span<clang::ASTContext *const> units,
                            std::span<clang::ASTContext *const> callers,
                            std::string_view root, int max_steps,
                            std::optional<std::span<const KernelFunction>>
                                known) {
  FuseProgram prog(units, root, FuseProgram::kFuseFiles, known);
  OpenedFiles opened = ReadOpenedFiles(prog, callers);
  References out = Follower(prog, CountedCode(count, units, callers, root),
                            opened.bit, max_steps)
                       .Follow();
  absl::btree_set<std::string> all(out.refused.begin(), out.refused.end());
  all.merge(opened.refused);
  bool no_sent_shape =
      out.refused.size() == 1 &&
      (out.refused[0] == "it has no pointer to what is sent" ||
       out.refused[0] == "it has two objects to send");
  if (!no_sent_shape) {
    absl::btree_set<std::string> gate =
        GateRefusals(prog, FuseProgram(callers, root, kIomapFiles, known),
                     count, units);
    all.insert(gate.begin(), gate.end());
  }
  out.refused.assign(all.begin(), all.end());
  return out;
}

}  // namespace dcfs
