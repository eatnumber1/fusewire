// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/reply_runner.h"

#include <array>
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
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_runner.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"

// Taken for granted, of every kernel:
// - a connection starts as zeros, and memset gives it nothing else. A bit of it
//   that no function here sets is 0: what is said is not of virtiofs, which
//   alone has submounts;
// - nobody stores in a reply once it is there, nor in a request but who is
//   given it.

namespace dcfs {
namespace {

using clang::BinaryOperator;
using clang::CallExpr;
using clang::Expr;
using clang::Stmt;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

// As in references.h: one that no kernel comes near.
constexpr int kMaxSteps = 1'000'000;

// What a base is, besides what the header has. What a request says that a
// struct of its reply is to be stored in, and then that one, each with the
// struct's name after it:
constexpr std::string_view kWillBe = "will be ";
constexpr std::string_view kReply = "the reply's ";
// Whether a pointer, which is at `from`, is an error:
constexpr std::string_view kIsError = "whether it is an error";
// The bytes of a reply, which are not below 0:
constexpr std::string_view kBytes = "bytes";
// A value that the reply alone decides starts with this, and one that it
// decides with something else too:
constexpr std::string_view kOfReply = "@";

// What a path did: it has a reply.
constexpr std::string_view kAnswered = "=";
// What a path learned starts with one of these, and goes on with what of:
constexpr char kTrue = '1';
constexpr char kFalse = '0';

bool IsLearned(std::string_view one) {
  return one.front() == kTrue || one.front() == kFalse;
}

// What a path learned when it did not learn `one`.
std::string Opposite(std::string one) {
  one.front() = one.front() == kTrue ? kFalse : kTrue;
  return one;
}

// The structs of a reply that tell what it gives the kernel.
constexpr std::array<std::string_view, 2> kReplies = {"fuse_entry_out",
                                                      "fuse_open_out"};

// The lvalue that `s` stores in; null when it stores in none.
const Expr *absl_nullable StoredIn(const Stmt *absl_nonnull s) {
  if (const BinaryOperator *assign = AssignmentOf(s)) {
    return assign->getLHS();
  }
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(s);
  return unary != nullptr && unary->isIncrementDecrementOp()
             ? unary->getSubExpr()
             : nullptr;
}

// Whether `f` has a fuse_args of who calls it, and stores in one what it asks
// for, of which node, or where the reply goes.
bool FillsItself(const FuseFunction &f) {
  bool given = absl::c_any_of(f.decl->parameters(),
                              [](const clang::ParmVarDecl *absl_nonnull p) {
                                return IsRecord(p->getType(), "fuse_args");
                              });
  return given && absl::c_any_of(f.stmts, [](const Stmt *absl_nonnull s) {
           std::string name = NameStoredIn(s);
           return name == "fuse_args.opcode" || name == "fuse_args.nodeid" ||
                  name == "fuse_args.out_argvar" || name == "fuse_arg.value";
         });
}

// Whether `f` goes one way only, from its start to its end.
bool GoesOneWay(const FuseFunction &f) {
  std::unique_ptr<PathBody> body = PathBodyOf(f.decl);
  return body->cfg != nullptr &&
         absl::c_all_of(*body->cfg,
                        [](const clang::CFGBlock *absl_nonnull block) {
                          return block->succ_size() <= 1;
                        });
}

// Whether `f` stores nothing itself, and calls nothing but fs/fuse's own.
bool OnlyLooks(const FuseFunction &f, const FuseProgram &program) {
  return absl::c_all_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    bool calls = llvm::isa<CallExpr>(s);
    return StoredIn(s) == nullptr && !llvm::isa<clang::AsmStmt>(s) &&
           (!calls || program.Ours(CalleeOf(s)) != nullptr);
  });
}

// The functions that `requests`, the rows of what is sent, name as senders.
absl::flat_hash_set<std::string> SendersOf(
    std::span<const std::string> requests) {
  constexpr std::string_view kVia = "via=";
  absl::flat_hash_set<std::string> senders;
  for (std::string_view row : requests) {
    for (std::string_view part : absl::StrSplit(row, " | ")) {
      if (absl::ConsumePrefix(&part, kVia)) {
        senders.emplace(part);
      }
    }
  }
  return senders;
}

// `v` in the name of what is made of it; empty when it is not of the reply and
// no number.
std::string KeyOf(const State &s, const Val &v) {
  if (v.kind == Kind::kInt) {
    return absl::StrCat(v.n);
  }
  std::string_view field = SaidOf(s, v);
  if (IsReply(field)) {
    return absl::StrCat("&", field, "+", v.n);
  }
  return IsOfReply(field) ? absl::StrCat(v.negated ? "!" : "", field, "+", v.n)
                          : "";
}

// Whether `lvalue` is a part of one of the entries of a READDIRPLUS.
bool IsOfStream(const Expr *absl_nonnull lvalue) {
  const Expr *at = lvalue->IgnoreParens();
  while (const auto *member = llvm::dyn_cast<clang::MemberExpr>(at)) {
    at = member->getBase()->IgnoreParenImpCasts();
    if (IsRecord(at->getType(), "fuse_direntplus")) {
      return true;
    }
  }
  return false;
}

// Whether `lvalue` is a bit-field: its address is nowhere.
bool IsBit(const Expr *absl_nonnull lvalue) {
  const clang::MemberExpr *member = MemberOf(lvalue);
  return member != nullptr && FieldOf(member)->isBitField();
}

// Makes each pointer that `is` an error.
void MakeError(State &s, PathCell is) {
  auto change = [&](Val &v) {
    if (v.kind == Kind::kPointer && v.base == is.first && v.n == is.second) {
      v = {.kind = Kind::kError};
    }
  };
  for (PathFrame &f : s.frames) {
    for (auto &[e, v] : f.values) {
      change(v);
    }
    change(f.returned);
  }
  for (auto &[cell, v] : s.cells) {
    change(v);
  }
}

bool IsError(const Val &v) {
  return v.kind == Kind::kError || (v.kind == Kind::kInt && v.n < 0);
}

// What IS_ERR says of `v`.
Val IsErr(State &s, const Val &v) {
  if (IsError(v) || v.kind == Kind::kInt) {
    return Val::Int(IsError(v) ? 1 : 0);
  }
  if (v.kind != Kind::kPointer) {
    return s.New();
  }
  return absl::StartsWith(SaidOf(s, v), kNoError) ||
                 s.bases.at(v.base).allocated
             ? Val::Int(0)
             : s.New({.from = PathCell{v.base, v.n},
                      .field = std::string(kIsError)});
}

// What `name`, one of the functions for errors, returns of `v`.
std::optional<Val> OfErrors(State &s, std::string_view name, const Val &v) {
  if (name == "ERR_PTR" || name == "PTR_ERR" || name == "ERR_CAST") {
    if (IsError(v)) {
      return Val{.kind = Kind::kError};
    }
    return v.IsZero() ? v : s.New();
  }
  if (name == "PTR_ERR_OR_ZERO") {
    Val error = IsErr(s, v);
    if (error.kind == Kind::kInt) {
      return error.IsZero() ? error : Val{.kind = Kind::kError};
    }
    return s.New();
  }
  return name == "IS_ERR" ? std::optional(IsErr(s, v)) : std::nullopt;
}

// The request that `e` is given, `given` being its arguments.
std::optional<ReplyRequest> RequestOf(const CallExpr *absl_nonnull e,
                                      const std::vector<Val> &given) {
  Val at;
  const clang::RecordDecl *args = nullptr;
  for (unsigned i = 0; i < e->getNumArgs(); ++i) {
    if (clang::QualType type = e->getArg(i)->getType();
        IsRecord(type, "fuse_args")) {
      at = given[i];
      args = RecordOf(type)->getDefinition();
    }
  }
  return args != nullptr && at.kind == Kind::kPointer
             ? std::optional(ReplyRequest{.at = at, .args = args})
             : std::nullopt;
}

// Whether no path of `counted` learned all of `learned`, as each learned the
// opposite of one of them.
bool Excludes(const PathLog &learned,
              const std::vector<const Fate *> &counted) {
  return absl::c_all_of(counted, [&](const Fate *absl_nonnull one) {
    return absl::c_any_of(learned, [&](const std::string &each) {
      return absl::c_binary_search(one->log, Opposite(each));
    });
  });
}

// The least of `learned` that excludes every path of `counted`; none when all
// of it does not.
std::optional<PathLog> LeastOf(const PathLog &learned,
                               const std::vector<const Fate *> &counted) {
  if (!Excludes(learned, counted)) {
    return std::nullopt;
  }
  for (const std::string &one : learned) {
    if (Excludes({one}, counted)) {
      return PathLog{one};
    }
  }
  PathLog least = learned;
  for (const std::string &one : learned) {
    PathLog less = least;
    less.erase(one);
    if (Excludes(less, counted)) {
      least = std::move(less);
    }
  }
  return least;
}

// The structs of the reply to `request` that are to be stored, each by the base
// it goes to.
absl::btree_map<int, std::string> StructsOf(const State &s,
                                            const ReplyRequest &request) {
  absl::btree_map<int, std::string> structs;
  for (const auto &[cell, v] : s.CellsOf(request.at.base)) {
    std::string_view said = SaidOf(s, v);
    if (absl::ConsumePrefix(&said, kWillBe) ||
        absl::ConsumePrefix(&said, kReply)) {
      structs.emplace(v.base, said);
    }
  }
  return structs;
}

}  // namespace

bool IsReply(std::string_view field) { return absl::StartsWith(field, kReply); }

bool IsOfReply(std::string_view field) {
  return absl::StartsWith(field, kOfReply);
}

std::string_view SaidOf(const State &s, const Val &v) {
  return v.kind == Kind::kPointer || v.kind == Kind::kTruth
             ? std::string_view(s.bases.at(v.base).field)
             : std::string_view();
}

PathLog LogOf(const State &s) { return {s.copied.begin(), s.copied.end()}; }

void SetLog(State &s, const PathLog &log) {
  s.copied.assign(log.begin(), log.end());
}

void Note(State &s, std::string_view one) {
  PathLog log = LogOf(s);
  log.emplace(one);
  SetLog(s, log);
}

bool HasReply(const State &s) {
  return absl::c_linear_search(s.copied, kAnswered);
}

bool IsEnd(std::string_view one) { return absl::StartsWith(one, "+"); }

const BinaryOperator *absl_nullable AssignmentOf(const Stmt *absl_nonnull s) {
  const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
  return assign != nullptr && assign->isAssignmentOp() ? assign : nullptr;
}

std::string NameStoredIn(const Stmt *absl_nonnull s) {
  const Expr *lvalue = StoredIn(s);
  return lvalue == nullptr ? "" : NameOfLvalue(lvalue);
}

bool HasStoreOf(const FuseFunction &f, std::string_view field) {
  return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    return NameStoredIn(s) == field;
  });
}

absl::btree_set<std::string> LookersAt(const FuseProgram &program,
                                       std::string_view name) {
  absl::btree_set<std::string> lookers;
  for (const auto &f : program.functions()) {
    absl::flat_hash_set<const Expr *> set;
    for (const Stmt *s : f->stmts) {
      if (const BinaryOperator *store = AssignmentOf(s)) {
        set.insert(store->getLHS()->IgnoreParens());
      }
    }
    if (absl::c_any_of(f->stmts, [&](const Stmt *absl_nonnull s) {
          const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
          return member != nullptr && !set.contains(member) &&
                 NameOfField(FieldOf(member)) == name;
        })) {
      lookers.insert(f->where);
    }
  }
  return lookers;
}

std::string_view AskedBy(const Stmt *absl_nonnull s) {
  const BinaryOperator *assign = AssignmentOf(s);
  if (assign == nullptr || NameStoredIn(s) != "fuse_arg.value") {
    return "";
  }
  clang::QualType type = assign->getRHS()->IgnoreParenCasts()->getType();
  const auto *one = absl::c_find_if(kReplies, [&](std::string_view name) {
    return type->isPointerType() && IsRecord(type, name);
  });
  return one == kReplies.end() ? "" : *one;
}

// --- The functions.

ReplyFunctions::Functions ReplyFunctions::LeadingTo(const Functions &to) const {
  return Those([&](const FuseFunction &f) {
    return absl::c_any_of(
        program_.LedToBy(f),
        [&](const FuseFunction *absl_nonnull one) { return to.contains(one); });
  });
}

ReplyFunctions::Functions ReplyFunctions::Those(
    absl::FunctionRef<bool(const FuseFunction &)> is) const {
  Functions those;
  for (const auto &f : program_.functions()) {
    if (is(*f)) {
      those.insert(f.get());
    }
  }
  return those;
}

ReplyFunctions::ReplyFunctions(
    const FuseProgram &program, std::span<const std::string> requests,
    std::span<const Opcode> opcodes,
    absl::FunctionRef<bool(const FuseFunction &)> matters)
    : program_(program), sends_(SendersOf(requests)) {
  for (const Opcode &one : opcodes) {
    opcodes_.emplace(one.value, one.name);
  }
  for (const auto &f : program.functions()) {
    for (const Stmt *s : f->stmts) {
      stored_.insert(NameStoredIn(s));
      const Expr *lvalue = StoredIn(s);
      stores_connection_ =
          stores_connection_ ||
          (lvalue != nullptr && !lvalue->getType()->isPointerType() &&
           IsRecord(lvalue->getType(), "fuse_conn"));
    }
  }
  matters_ = LeadingTo(Those(matters));
  fills_ = LeadingTo(Those(FillsItself));
  straight_ = Those(GoesOneWay);
  Functions impure = LeadingTo(
      Those([&](const FuseFunction &f) { return !OnlyLooks(f, program); }));
  pure_ = Those([&](const FuseFunction &f) { return !impure.contains(&f); });
}

std::string_view ReplyFunctions::OpcodeOf(const Val &opcode) const {
  auto it = opcodes_.find(opcode.kind == Kind::kInt ? opcode.n : -1);
  return it == opcodes_.end() ? std::string_view() : it->second;
}

// --- A request.

Val HeldIn(const State &s, const Val &at,
           const clang::RecordDecl *absl_nullable record,
           std::string_view name) {
  const clang::FieldDecl *field = FieldNamed(record, name);
  return field == nullptr || at.kind != Kind::kPointer
             ? Val{}
             : s.Held({at.base, at.n + PlaceOf(field)}, WidthOf(field))
                   .value_or(Val{});
}

Val ReplyRequest::Held(const State &s, std::string_view name) const {
  return FieldNamed(args, name) == nullptr ? Val::Int(0)
                                           : HeldIn(s, at, args, name);
}

Val ReplyRequest::Argument(const State &s, int64_t bits) const {
  const clang::FieldDecl *in_args = FieldNamed(args, "in_args");
  if (in_args == nullptr) {
    return {};
  }
  Val value = HeldIn(
      s, Val::At(at.base, at.n + PlaceOf(in_args)),
      RecordOf(in_args->getType()->getAsArrayTypeUnsafe()->getElementType()),
      "value");
  return value.kind == Kind::kPointer
             ? s.Held({value.base, value.n}, bits).value_or(Val{})
             : Val{};
}

// --- What a path learned.

ReplyRunner::ReplyRunner(const ReplyFunctions &known, bool reply)
    : PathRunner(kMaxSteps, /*counts=*/true), known_(known), reply_(reply) {}

void ReplyRunner::Refuse(std::string_view why) {
  if (Refused()) {
    return;
  }
  why_ = running_.empty() ? std::string(why)
                          : absl::StrCat(NameOf(running_.back()), ": ", why);
}

void ReplyRunner::Say(const std::string &key, const Expr *absl_nonnull e) {
  Text text = {.depth = running_.size(), .written = WrittenAs(*e, Context())};
  auto [it, is_new] = texts_.try_emplace(key, text);
  // As the function writes it that was run first, and as short as it does.
  auto order = [](const Text &one) {
    return std::pair(one.depth, one.written.size());
  };
  if (order(text) < order(it->second)) {
    it->second = std::move(text);
  }
}

Val ReplyRunner::MadeOf(State &s, std::string key, const Expr *absl_nonnull e) {
  Say(key, e);
  PathLog log = LogOf(s);
  if (log.contains(absl::StrCat(std::string(1, kTrue), key))) {
    return Val::NonZero();
  }
  if (log.contains(absl::StrCat(std::string(1, kFalse), key))) {
    return Val::Int(0);
  }
  return s.New({.field = std::move(key)});
}

Val ReplyRunner::Made(State &s, std::string_view of,
                      const std::vector<Val> &given, const Expr *absl_nonnull e,
                      bool same_again) {
  std::vector<std::string> keys;
  absl::c_transform(given, std::back_inserter(keys),
                    [&](const Val &v) { return KeyOf(s, v); });
  bool none = absl::c_none_of(given, [&](const Val &v) {
    std::string_view field = SaidOf(s, v);
    return IsReply(field) || IsOfReply(field);
  });
  if (none) {
    return {};
  }
  std::string key =
      absl::StrCat(kOfReply, of, "(", absl::StrJoin(keys, ","), ")");
  if (same_again && !absl::c_linear_search(keys, "")) {
    return MadeOf(s, std::move(key), e);
  }
  // Another each time.
  absl::StrAppend(&key, "#", e->getExprLoc().getRawEncoding());
  Say(key, e);
  return s.New({.field = std::move(key)});
}

std::string ReplyRunner::TextOf(std::string_view learned) const {
  auto it = texts_.find(learned.substr(1));
  return absl::StrCat(
      learned.front() == kTrue ? "" : "not ",
      it == texts_.end() ? learned.substr(1) : it->second.written);
}

// --- Replies.

void ReplyRunner::Settle(const State &s, bool last) {
  if (HasReply(s)) {
    fates_.insert({.log = s.copied, .last = last});
  }
}

void ReplyRunner::Begin(State &s,
                        const absl::btree_map<int, std::string> &structs) {
  Settle(s, /*last=*/false);
  s.copied = {std::string(kAnswered)};
  for (auto &[id, b] : s.bases) {
    if (IsOfReply(b.field) || IsReply(b.field)) {
      b.field.clear();
    }
  }
  for (const auto &[base, name] : structs) {
    PathBase &reply = s.bases.at(base);
    reply.field = absl::StrCat(kReply, name);
    reply.own = true;
    s.Lose(base);
  }
}

void ReplyRunner::Ended(State &s, std::string_view what,
                        std::string_view twice) {
  PathLog log = LogOf(s);
  if (absl::c_any_of(log, IsEnd)) {
    Refuse(twice);
  }
  Note(s, what);
}

ReplyRunner::Outcomes ReplyRunner::One(State s, Val returned) {
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

// --- Memory.

const clang::RecordDecl *absl_nullable StructOf(
    const Expr *absl_nonnull lvalue) {
  const clang::MemberExpr *member = MemberOf(lvalue);
  return member == nullptr ? nullptr : RecordOf(member->getBase()->getType());
}

// Where that struct is, `lvalue` being at `address`.
Val StructAt(Val address, const Expr *absl_nonnull lvalue) {
  if (const clang::MemberExpr *member = MemberOf(lvalue)) {
    address.n -= PlaceOf(FieldOf(member));
  }
  return address;
}

Val ReplyRunner::Load(State &s, const Val &address,
                      const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kStatic) {
    return LoadStatic(address);
  }
  if (address.kind != Kind::kPointer) {
    return s.New();
  }
  if (!IsReply(SaidOf(s, address)) && IsOfStream(lvalue)) {
    Begin(s, {{address.base, "fuse_direntplus"}});
  }
  PathCell cell = {address.base, address.n};
  int64_t width = WidthOf(lvalue, Context());
  std::optional<Val> known = s.Held(cell, width);
  if (known.has_value() && known->kind != Kind::kAny) {
    if (std::string_view field = SaidOf(s, *known);
        IsReply(SaidOf(s, address)) && IsOfReply(field)) {
      Say(std::string(field), lvalue);
    }
    return *known;
  }
  if (IsReply(SaidOf(s, address))) {
    return LoadReply(s, address, lvalue);
  }
  std::string name = NameOfLvalue(lvalue);
  if (absl::StartsWith(name, "fuse_conn.") && !known_.IsStored(name) &&
      !known_.StoresConnection() && IsBit(lvalue)) {
    return Val::Int(0);
  }
  Val v = Loaded(s, address, name).value_or(Val{});
  if (v.kind == Kind::kAny) {
    v = s.New();
  }
  // Nobody else stores there, so it is the same the next time.
  if (Stays(SaidOf(s, address)) && !IsBit(lvalue)) {
    s.Put(cell, width, v);
  }
  return v;
}

Val ReplyRunner::LoadReply(State &s, const Val &address,
                           const Expr *absl_nonnull lvalue) {
  int64_t width = WidthOf(lvalue, Context());
  std::string name = absl::StrCat(kOfReply, NameOfLvalue(lvalue));
  Val v = MadeOf(s,
                 name == kNodeid || name == kFh
                     ? name
                     : absl::StrCat(kOfReply, SaidOf(s, address), "+",
                                    address.n, ":", width),
                 lvalue);
  s.Put({address.base, address.n}, width, v);
  return v;
}

void ReplyRunner::Store(State &s, const Val &address, Val v,
                        const Expr *absl_nonnull lvalue) {
  if (address.kind != Kind::kPointer && address.kind != Kind::kWithin) {
    s.DropShared();
    return;
  }
  std::string name = NameOfLvalue(lvalue);
  if (Stored(s, address, v, lvalue, name)) {
    return;
  }
  if (!s.IsLocal(address.base)) {
    s.EraseCells([&](const auto &cell) {
      int base = cell.first.first;
      return base != address.base && s.IsShared(base) &&
             !Stays(s.bases.at(base).field);
    });
  }
  if (address.kind == Kind::kWithin) {
    s.Lose(address.base);
    return;
  }
  std::string &field = s.bases.at(address.base).field;
  if (field.empty() && (absl::StartsWith(name, "fuse_args.") ||
                        absl::StartsWith(name, "fuse_arg."))) {
    field = kRequest;
  }
  s.Put({address.base, address.n}, WidthOf(lvalue, Context()),
        v.kind == Kind::kAny ? s.New() : v);
}

void ReplyRunner::Assigning(State &s, const BinaryOperator *absl_nonnull e,
                            const Val &v) {
  std::string_view asked = AskedBy(e);
  if (asked.empty()) {
    return;
  }
  if (v.kind != Kind::kPointer || v.n != 0) {
    Refuse("the entry of a reply goes to what is not known");
    return;
  }
  s.bases.at(v.base).field = absl::StrCat(kWillBe, asked);
}

bool ReplyRunner::Stays(std::string_view field) const {
  return IsReply(field) || field == kRequest ||
         absl::StartsWith(field, kWillBe);
}

void ReplyRunner::GiveOthers(State &s, const std::vector<Val> &given) const {
  // Nobody stores in a reply; and who stores in a request what is asked of it
  // is run (ReplyFunctions::FillsRequest).
  auto stays = [&](int base) { return Stays(s.bases.at(base).field); };
  absl::btree_map<PathCell, Val> cells;
  absl::btree_set<int> zeroed;
  for (const auto &[cell, v] : s.cells) {
    if (stays(cell.first)) {
      cells.emplace(cell, v);
    }
  }
  for (const auto &[id, b] : s.bases) {
    if (b.zeroed && stays(id)) {
      zeroed.insert(id);
    }
  }
  for (int base : s.Give(given)) {
    if (!s.IsShared(base) && !stays(base)) {
      s.Lose(base);
    }
  }
  s.DropShared();
  for (const auto &[cell, v] : cells) {
    s.cells.insert_or_assign(cell, v);
  }
  for (int base : zeroed) {
    s.bases.at(base).zeroed = true;
  }
}

// --- Values.

Val ReplyRunner::Narrowed(State &s, const Val &v) {
  // The number of an error fits any, and so does the length of a reply.
  if (v.kind == Kind::kError || SaidOf(s, v) == kBytes) {
    return v;
  }
  return IsOfReply(SaidOf(s, v))
             ? s.New({.field = absl::StrCat(SaidOf(s, v), ",narrow")})
             : Val{};
}

std::optional<Val> ReplyRunner::Ordered(State &s,
                                        const BinaryOperator *absl_nonnull e,
                                        const Val &left, const Val &right) {
  bool below = left.kind == Kind::kError;
  if (!right.IsZero() || (!below && SaidOf(s, left) != kBytes)) {
    return std::nullopt;
  }
  switch (e->getOpcode()) {
    case clang::BO_LT:
      return Val::Int(below ? 1 : 0);
    case clang::BO_GE:
      return Val::Int(below ? 0 : 1);
    default:
      return below ? std::optional(
                         Val::Int(e->getOpcode() == clang::BO_LE ? 1 : 0))
                   : std::nullopt;
  }
}

Val ReplyRunner::Computed(State &s, const BinaryOperator *absl_nonnull e,
                          const Val &v, const Val &left, const Val &right) {
  if (v.kind != Kind::kAny) {
    return v;
  }
  return Made(s, e->getOpcodeStr().str(), {left, right}, e,
              /*same_again=*/true);
}

void ReplyRunner::Learned(State &s, const Val &v, bool nonzero) {
  if ((v.kind != Kind::kPointer && v.kind != Kind::kTruth) || v.n != 0) {
    return;
  }
  PathBase b = s.bases.at(v.base);
  bool is = nonzero != v.negated;
  if (b.field == kIsError && b.from.has_value()) {
    if (is) {
      MakeError(s, *b.from);
    } else if (std::string &field = s.bases.at(b.from->first).field;
               field.empty()) {
      field = kNoError;
    }
  }
  if (!IsOfReply(b.field)) {
    return;
  }
  std::string learned =
      absl::StrCat(std::string(1, is ? kTrue : kFalse), b.field);
  PathLog log = LogOf(s);
  log.erase(Opposite(learned));  // of what may be another each time
  log.insert(std::move(learned));
  SetLog(s, log);
}

// --- Calls.

std::optional<Val> ReplyRunner::Common(State &s, std::string_view name,
                                       const std::vector<Val> &given) const {
  if (given.empty()) {
    return std::nullopt;
  }
  if (name == "memset" && Stays(SaidOf(s, given[0]))) {
    // What it had is gone: it is a reply no more.
    s.Lose(given[0].base);
    s.bases.at(given[0].base).field = kRequest;
    return given[0];
  }
  return name == "__builtin_expect" ? given[0] : OfErrors(s, name, given[0]);
}

ReplyRunner::Outcomes ReplyRunner::Send(State s, const CallExpr *absl_nonnull e,
                                        const std::vector<Val> &given) {
  std::optional<ReplyRequest> request = RequestOf(e, given);
  if (!request.has_value()) {
    if (MustKnowRequest()) {
      Refuse("it sends what is not known");
    } else {
      SentUnknown(s, e);
    }
    GiveOthers(s, given);
    Val returned = s.New();
    return One(std::move(s), returned);
  }
  Sent(s, *request);
  if (std::optional<Outcomes> answers = Answered(s, *request, e, given)) {
    return *std::move(answers);
  }
  absl::btree_map<int, std::string> structs = StructsOf(s, *request);
  Val varies = request->Held(s, "out_argvar");
  GiveOthers(s, given);
  if (structs.empty()) {
    Val returned = s.New();
    return One(std::move(s), returned);
  }
  Outcomes out = One(s, {.kind = Kind::kError});
  if (HasReply(s)) {
    Refuse("it asks for a second entry");
  }
  Begin(s, structs);
  Val returned = varies.kind == Kind::kInt && varies.n != 0
                     ? s.New({.field = std::string(kBytes)})
                     : Val::Int(0);
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

ReplyRunner::Outcomes ReplyRunner::CallOurs(State s,
                                            const CallExpr *absl_nonnull e,
                                            const FuseFunction &f,
                                            const std::vector<Val> &given) {
  if (known_.IsPure(f) && absl::c_none_of(given, [&](const Val &v) {
        return KeyOf(s, v).empty();
      })) {
    Val v = Made(s, NameOf(f.decl), given, e, /*same_again=*/true);
    if (v.kind != Kind::kAny) {
      return One(std::move(s), v);
    }
  }
  bool request = absl::c_any_of(e->arguments(), [](const Expr *absl_nonnull a) {
    return IsRecord(a->getType(), "fuse_args");
  });
  if (known_.Matters(f) || known_.IsStraight(f) ||
      (request && known_.FillsRequest(f))) {
    return Run(f.decl, given, std::move(s));
  }
  GiveOthers(s, given);
  Val returned = s.New();
  return One(std::move(s), returned);
}

ReplyRunner::Outcomes ReplyRunner::Call(State s,
                                        const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const clang::FunctionDecl *callee = e->getDirectCallee();
  std::string name(callee == nullptr ? "" : NameOf(callee));
  const FuseFunction *ours = known_.program().Ours(callee);
  if (known_.Sends(name) && (ours == nullptr || !RunsSender(*ours))) {
    return Send(std::move(s), e, given);
  }
  if (std::optional<Outcomes> ends = Named(s, name, e, given)) {
    return *std::move(ends);
  }
  if (std::optional<Val> v = Common(s, name, given)) {
    return One(std::move(s), *v);
  }
  if (ours != nullptr) {
    return CallOurs(std::move(s), e, *ours, given);
  }
  Val made;
  if (!name.empty()) {
    made = Made(s, name, given, e, /*same_again=*/false);
  }
  GiveOthers(s, given);
  Val returned = made.kind == Kind::kAny ? s.New() : made;
  return One(std::move(s), returned);
}

Val ReplyRunner::Argument(State &s, const clang::ParmVarDecl &parameter) {
  // Of a request that it is given nobody else has it yet.
  bool request = IsRecord(parameter.getType(), "fuse_args");
  return s.New({.nonzero = request,
                .own = request,
                .field = request ? std::string(kRequest) : std::string()});
}

void ReplyRunner::Follow(const FuseFunction &f) {
  State s;
  if (!reply_) {
    Note(s, kAnswered);
  }
  std::vector<Val> arguments;
  for (const clang::ParmVarDecl *parameter : f.decl->parameters()) {
    arguments.push_back(Argument(s, *parameter));
  }
  for (Outcome &end : Run(f.decl, arguments, std::move(s))) {
    Returned(end.state, end.returned);
    Settle(end.state, /*last=*/true);
  }
}

// --- What it comes to.

std::string ReplyRunner::TextOfAll(const PathLog &learned,
                                   std::string_view between) const {
  return absl::StrJoin(
      learned, between,
      [&](std::string *absl_nonnull out, const std::string &each) {
        absl::StrAppend(out, TextOf(each));
      });
}

std::optional<std::string> ReplyRunner::Unended(std::string &why) const {
  std::vector<const Fate *> ended;
  for (const Fate &one : fates_) {
    if (absl::c_any_of(one.log, IsEnd)) {
      ended.push_back(&one);
    }
  }
  // What is learned of those that are not, and whether one came after such.
  absl::btree_map<std::string, bool> none;
  for (const Fate &one : fates_) {
    if (absl::c_any_of(one.log, IsEnd)) {
      continue;
    }
    PathLog learned;
    absl::c_copy_if(one.log, std::inserter(learned, learned.end()), IsLearned);
    std::optional<PathLog> least = LeastOf(learned, ended);
    if (!least.has_value()) {
      why = TextOfAll(learned, ", ");
      return std::nullopt;
    }
    bool &goes_on = none[TextOfAll(*least, " and ")];
    goes_on = goes_on || !one.last;
  }
  std::string text;
  bool stream =
      absl::c_any_of(fates_, [](const Fate &one) { return !one.last; });
  for (const auto &[learned, goes_on] : none) {
    absl::StrAppend(&text,
                    stream && !goes_on ? "; none, nor of those after it, if "
                                       : "; none if ",
                    learned);
  }
  return text;
}

PathLog ReplyRunner::Ends() const {
  PathLog ends;
  for (const Fate &one : fates_) {
    if (auto end = absl::c_find_if(one.log, IsEnd); end != one.log.end()) {
      ends.insert(end->substr(1));
    }
  }
  return ends;
}

}  // namespace dcfs
