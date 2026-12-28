// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/lookups.h"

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
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_runner.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"

// What is taken for granted of the kernel, and of no function of fs/fuse:
// - iget5_locked and new_inode return an inode or null, and the first one that
//   fs/fuse's callbacks, which compare and store the nodeid, take for that of
//   the number it is given;
// - d_splice_alias returns an error that it is given;
// - a connection starts as zeros, and memset gives it nothing else. A bit of it
//   that no function here sets is 0: what is said is not of virtiofs, which
//   alone has submounts;
// - nobody stores in a reply once it is there, nor in a request but who is
//   given it.
namespace dcfs {
namespace {

using clang::ASTContext;
using clang::BinaryOperator;
using clang::CallExpr;
using clang::Expr;
using clang::FunctionDecl;
using clang::Stmt;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

// As in references.h: one that no kernel comes near.
constexpr int kMaxSteps = 1'000'000;

// A nodeid, and a number of lookups: a u64 (include/uapi/linux/fuse.h).
constexpr int64_t kNumberBits = 64;

// ---- What a base is (PathBase::field) ----

// What a request says that the entry is to be stored in:
constexpr std::string_view kWillBe = "will be the entry";
// The entry of the reply that is at hand, with what is around it:
constexpr std::string_view kEntry = "the entry";
// A request:
constexpr std::string_view kRequest = "a request";
// An inode with the nodeid of the entry:
constexpr std::string_view kInode = "its inode";
// A pointer that is no error:
constexpr std::string_view kNoError = "no error";
// Whether a pointer, which is at `from`, is one:
constexpr std::string_view kIsError = "whether it is an error";
// The nodeid of the inode at `from`:
constexpr std::string_view kNodeidOf = "a nodeid";
// The lookups of an inode, and one more and one less:
constexpr std::string_view kCount = "nlookup";
constexpr std::string_view kMore = "nlookup + 1";
constexpr std::string_view kLess = "nlookup - 1";
// The bytes of a reply, which are not below 0:
constexpr std::string_view kBytes = "bytes";
// A value that the entry alone decides starts with this, and one that it
// decides with something else too:
constexpr std::string_view kOfEntry = "@";
constexpr std::string_view kNodeid = "@nodeid";

bool IsOfEntry(std::string_view field) {
  return absl::StartsWith(field, kOfEntry);
}

// ---- What a path did (PathState::copied, in order and once each) ----

// It has a reply with an entry.
constexpr std::string_view kAnswered = "=";
// It counted the entry:
constexpr std::string_view kCounted = "+counted";
// It sent a FORGET of one, by the queue that is for them, or as any request:
constexpr std::string_view kQueued = "+queue";
constexpr std::string_view kAsked = "+request";
// What a path learned starts with one of these, and goes on with what of:
constexpr char kTrue = '1';
constexpr char kFalse = '0';

using Log = absl::btree_set<std::string>;

Log LogOf(const State &s) { return {s.copied.begin(), s.copied.end()}; }
void SetLog(State &s, const Log &log) {
  s.copied.assign(log.begin(), log.end());
}
void Note(State &s, std::string_view one) {
  Log log = LogOf(s);
  log.emplace(one);
  SetLog(s, log);
}
bool IsEnd(std::string_view one) { return absl::StartsWith(one, "+"); }
bool IsLearned(std::string_view one) {
  return one.front() == kTrue || one.front() == kFalse;
}

// What a path learned when it did not learn `one`.
std::string Opposite(std::string one) {
  one.front() = one.front() == kTrue ? kFalse : kTrue;
  return one;
}

// ---- The functions ----

// What is known of every function of a kernel.
class Known {
 public:
  Known(const FuseProgram &program, std::span<const std::string> requests,
        std::span<const Opcode> opcodes);

  const FuseProgram &program() const { return program_; }
  // Whether `name` sends the request that it is given.
  bool Sends(std::string_view name) const { return sends_.contains(name); }
  bool IsForget(const Val &opcode) const {
    return opcode.kind == Kind::kInt && opcode.n == forget_;
  }
  // Whether a call of `f` may count or forget a lookup, or ask for an entry.
  bool Counts(const FuseFunction &f) const { return counts_.contains(&f); }
  // Whether it says in the request it is given what that is, or where its reply
  // goes.
  bool FillsRequest(const FuseFunction &f) const { return fills_.contains(&f); }
  // Whether it goes one way only.
  bool IsStraight(const FuseFunction &f) const {
    return straight_.contains(&f);
  }
  // Whether what it returns is a matter of what it is given alone, and it does
  // nothing else.
  bool IsPure(const FuseFunction &f) const { return pure_.contains(&f); }
  // Whether something stores in the field `name`.
  bool IsStored(std::string_view name) const { return stored_.contains(name); }
  // Whether something stores in a whole struct fuse_conn.
  bool StoresConnection() const { return stores_connection_; }

 private:
  using Functions = absl::flat_hash_set<const FuseFunction *>;

  bool CountsItself(const FuseFunction &f) const;
  // The functions that `is` holds for.
  Functions Those(absl::FunctionRef<bool(const FuseFunction &)> is) const;
  Functions LeadingTo(const Functions &to) const;

  const FuseProgram &program_;
  int64_t forget_;
  absl::flat_hash_set<std::string> sends_;
  absl::flat_hash_set<std::string> stored_;
  bool stores_connection_ = false;
  Functions counts_;
  Functions fills_;
  Functions straight_;
  Functions pure_;
};

// The assignment that `s` is; null for anything else.
const BinaryOperator *absl_nullable AssignmentOf(const Stmt *absl_nonnull s) {
  const auto *assign = llvm::dyn_cast<BinaryOperator>(s);
  return assign != nullptr && assign->isAssignmentOp() ? assign : nullptr;
}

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

std::string NameStoredIn(const Stmt *absl_nonnull s) {
  const Expr *lvalue = StoredIn(s);
  return lvalue == nullptr ? "" : NameOfLvalue(lvalue);
}

// Whether `e` points to the entry of a reply.
bool PointsToEntry(const Expr *absl_nonnull e) {
  clang::QualType type = e->IgnoreParenCasts()->getType();
  return type->isPointerType() && IsRecord(type, "fuse_entry_out");
}

// Whether `s` says that a reply's entry is to be stored somewhere.
bool AsksForEntry(const Stmt *absl_nonnull s) {
  const BinaryOperator *assign = AssignmentOf(s);
  return assign != nullptr && NameStoredIn(s) == "fuse_arg.value" &&
         PointsToEntry(assign->getRHS());
}

bool Known::CountsItself(const FuseFunction &f) const {
  return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    std::string name = NameStoredIn(s);
    if (name == "fuse_inode.nlookup" || name == "fuse_forget_one.nlookup" ||
        AsksForEntry(s)) {
      return true;
    }
    const BinaryOperator *assign = AssignmentOf(s);
    return assign != nullptr && name == "fuse_args.opcode" &&
           ConstantOf(assign->getRHS(), f.decl->getASTContext()) == forget_;
  });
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

// The functions that lead to one of `to`, and those.
Known::Functions Known::LeadingTo(const Functions &to) const {
  return Those([&](const FuseFunction &f) {
    return absl::c_any_of(
        program_.LedToBy(f),
        [&](const FuseFunction *absl_nonnull one) { return to.contains(one); });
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

int64_t ForgetOf(std::span<const Opcode> opcodes) {
  auto forget = absl::c_find_if(
      opcodes, [](const Opcode &one) { return one.name == "FUSE_FORGET"; });
  return forget == opcodes.end() ? 0 : forget->value;
}

Known::Functions Known::Those(
    absl::FunctionRef<bool(const FuseFunction &)> is) const {
  Functions those;
  for (const auto &f : program_.functions()) {
    if (is(*f)) {
      those.insert(f.get());
    }
  }
  return those;
}

Known::Known(const FuseProgram &program, std::span<const std::string> requests,
             std::span<const Opcode> opcodes)
    : program_(program),
      forget_(ForgetOf(opcodes)),
      sends_(SendersOf(requests)) {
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
  counts_ =
      LeadingTo(Those([&](const FuseFunction &f) { return CountsItself(f); }));
  fills_ = LeadingTo(Those(FillsItself));
  straight_ = Those(GoesOneWay);
  Functions impure = LeadingTo(
      Those([&](const FuseFunction &f) { return !OnlyLooks(f, program); }));
  pure_ = Those([&](const FuseFunction &f) { return !impure.contains(&f); });
}

// ---- The paths ----

// What became of one entry.
struct Fate {
  std::vector<std::string> log = {};  // PathState::copied
  bool last = false;  // the function ended, and looked at no entry after it

  auto operator<=>(const Fate &) const = default;
};

// What `v` is said to be; empty for what nothing is.
std::string_view SaidOf(const State &s, const Val &v) {
  return v.kind == Kind::kPointer || v.kind == Kind::kTruth
             ? std::string_view(s.bases.at(v.base).field)
             : std::string_view();
}

// `v` in the name of what is made of it; empty when it is not of the entry and
// no number.
std::string KeyOf(const State &s, const Val &v) {
  if (v.kind == Kind::kInt) {
    return absl::StrCat(v.n);
  }
  std::string_view field = SaidOf(s, v);
  if (field == kEntry) {
    return absl::StrCat("&", v.n);
  }
  return IsOfEntry(field) ? absl::StrCat(v.negated ? "!" : "", field, "+", v.n)
                          : "";
}

// Whether the field `nodeid` of the struct at `at`, a `record`, has the entry's
// nodeid.
bool HasNodeid(const State &s, const Val &at,
               const clang::RecordDecl *absl_nullable record) {
  const clang::FieldDecl *nodeid = FieldNamed(record, "nodeid");
  if (nodeid == nullptr || at.kind != Kind::kPointer) {
    return false;
  }
  std::optional<Val> held =
      s.Held({at.base, at.n + PlaceOf(nodeid)}, WidthOf(nodeid));
  return held.has_value() && held->kind == Kind::kPointer && held->n == 0 &&
         SaidOf(s, *held) == kNodeid;
}

// Whether `request`, a FORGET, is of the entry's node and of one lookup.
bool IsForgetOfEntry(const State &s, const Val &request,
                     const clang::RecordDecl *absl_nonnull args) {
  const clang::FieldDecl *in_args = FieldNamed(args, "in_args");
  if (in_args == nullptr || !HasNodeid(s, request, args)) {
    return false;
  }
  // The first argument, struct fuse_forget_in, has the number alone.
  const clang::FieldDecl *value = FieldNamed(
      RecordOf(in_args->getType()->getAsArrayTypeUnsafe()->getElementType()),
      "value");
  Val argument =
      s.Held({request.base, request.n + PlaceOf(in_args) + PlaceOf(value)},
             WidthOf(value))
          .value_or(Val{});
  Val number =
      argument.kind == Kind::kPointer
          ? s.Held({argument.base, argument.n}, kNumberBits).value_or(Val{})
          : Val{};
  return number.kind == Kind::kInt && number.n == 1;
}

class LookupRunner : private PathRunner {
 public:
  // Where not `reply`, what is run has no reply, and looks up one inode of its
  // own: that is the entry then.
  LookupRunner(const Known &known, bool reply)
      : PathRunner(kMaxSteps, /*counts=*/true), known_(known), reply_(reply) {}

  // Runs `f`, and finds the fate of each entry that it is given.
  void Follow(const FuseFunction &f);

  const std::string &why() const { return why_; }
  const absl::btree_set<Fate> &fates() const { return fates_; }
  // How the kernel writes what a path learned.
  std::string TextOf(std::string_view learned) const;

 private:
  void Refuse(std::string_view why) override {
    if (Refused()) {
      return;
    }
    why_ = running_.empty() ? std::string(why)
                            : absl::StrCat(NameOf(running_.back()), ": ", why);
  }
  bool Refused() const override { return !why_.empty(); }
  std::string WhereOf(const FunctionDecl *absl_nonnull f) const override {
    return std::string(NameOf(f));
  }

  Val Load(State &s, const Val &address,
           const Expr *absl_nonnull lvalue) override;
  // The same for what is not of the entry, and of which nothing is held.
  Val LoadOther(State &s, const Val &address,
                const Expr *absl_nonnull lvalue) const;
  void Store(State &s, const Val &address, Val v,
             const Expr *absl_nonnull lvalue) override;
  Outcomes Call(State s, const CallExpr *absl_nonnull e) override;
  void Assembly(State &s, const std::vector<Val> &given) override {
    GiveOthers(s, given);
  }
  void Cleanup(State &s) override { GiveOthers(s, {}); }
  void Assigning(State &s, const BinaryOperator *absl_nonnull e,
                 const Val &v) override;
  std::optional<Val> Added(State &s, clang::BinaryOperatorKind op,
                           const Val &left, const Val &right) override;
  Val Narrowed(State &s, const Val &v) override;
  std::optional<Val> Ordered(State &s, const BinaryOperator *absl_nonnull e,
                             const Val &left, const Val &right) override;
  Val Computed(State &s, const BinaryOperator *absl_nonnull e, const Val &v,
               const Val &left, const Val &right) override;
  void Learned(State &s, const Val &v, bool nonzero) override;

  // `e` is one way that the kernel writes what `key` names.
  void Say(const std::string &key, const Expr *absl_nonnull e);
  // What `e` is, which `of`, a call or an operation, makes of `given`.
  Val Made(State &s, std::string_view of, const std::vector<Val> &given,
           const Expr *absl_nonnull e, bool same_again);
  Val MadeOf(State &s, std::string key, const Expr *absl_nonnull e);

  // Others have `given`, and may do with memory what they like.
  static void GiveOthers(State &s, const std::vector<Val> &given);
  // Another entry is looked at from here on, that of `base`.
  void Begin(State &s, int base);
  void Settle(const State &s, bool last);
  // The path did `what` of the entry.
  void Ended(State &s, std::string_view what);
  void StoreCount(State &s, const Val &address, const Val &v);
  static Outcomes One(State s, Val returned) {
    Outcomes out;
    out.push_back({.state = std::move(s), .returned = returned});
    return out;
  }
  // The end of a call of one of the functions that are known by name.
  std::optional<Val> Named(State &s, std::string_view name,
                           const std::vector<Val> &given) const;
  Outcomes Send(State s, const CallExpr *absl_nonnull e,
                const std::vector<Val> &given);

  const Known &known_;
  bool reply_;
  std::string why_;
  absl::btree_set<Fate> fates_;
  // How a function writes something, and how many called it.
  struct Text {
    size_t depth = 0;
    std::string written = {};
  };
  absl::flat_hash_map<std::string, Text> texts_;
};

void LookupRunner::Say(const std::string &key, const Expr *absl_nonnull e) {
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

Val LookupRunner::MadeOf(State &s, std::string key,
                         const Expr *absl_nonnull e) {
  Say(key, e);
  Log log = LogOf(s);
  if (log.contains(absl::StrCat(std::string(1, kTrue), key))) {
    return Val::NonZero();
  }
  if (log.contains(absl::StrCat(std::string(1, kFalse), key))) {
    return Val::Int(0);
  }
  return s.New({.field = std::move(key)});
}

Val LookupRunner::Made(State &s, std::string_view of,
                       const std::vector<Val> &given,
                       const Expr *absl_nonnull e, bool same_again) {
  std::vector<std::string> keys;
  absl::c_transform(given, std::back_inserter(keys),
                    [&](const Val &v) { return KeyOf(s, v); });
  bool none = absl::c_none_of(given, [&](const Val &v) {
    std::string_view field = SaidOf(s, v);
    return field == kEntry || IsOfEntry(field);
  });
  if (none) {
    return {};
  }
  std::string key =
      absl::StrCat(kOfEntry, of, "(", absl::StrJoin(keys, ","), ")");
  if (same_again && !absl::c_linear_search(keys, "")) {
    return MadeOf(s, std::move(key), e);
  }
  // Another each time.
  absl::StrAppend(&key, "#", e->getExprLoc().getRawEncoding());
  Say(key, e);
  return s.New({.field = std::move(key)});
}

std::string LookupRunner::TextOf(std::string_view learned) const {
  auto it = texts_.find(learned.substr(1));
  return absl::StrCat(
      learned.front() == kTrue ? "" : "not ",
      it == texts_.end() ? learned.substr(1) : it->second.written);
}

// --- Entries.

void LookupRunner::Settle(const State &s, bool last) {
  if (absl::c_linear_search(s.copied, kAnswered)) {
    fates_.insert({.log = s.copied, .last = last});
  }
}

void LookupRunner::Begin(State &s, int base) {
  Settle(s, /*last=*/false);
  s.copied = {std::string(kAnswered)};
  for (auto &[id, b] : s.bases) {
    if (IsOfEntry(b.field) || b.field == kEntry || b.field == kInode) {
      b.field.clear();
    }
  }
  PathBase &entry = s.bases.at(base);
  entry.field = kEntry;
  entry.own = true;
  s.Lose(base);
}

void LookupRunner::Ended(State &s, std::string_view what) {
  Log log = LogOf(s);
  if (absl::c_any_of(log, IsEnd)) {
    Refuse("it counts one entry twice, or forgets one that it counted");
  }
  Note(s, what);
}

// --- Memory.

// The struct that `lvalue` is a field of, where it is one.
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

Val LookupRunner::Load(State &s, const Val &address,
                       const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kStatic) {
    return LoadStatic(address);
  }
  if (address.kind != Kind::kPointer) {
    return s.New();
  }
  if (SaidOf(s, address) != kEntry && IsOfStream(lvalue)) {
    Begin(s, address.base);
  }
  PathCell cell = {address.base, address.n};
  int64_t width = WidthOf(lvalue, Context());
  std::optional<Val> known = s.Held(cell, width);
  if (known.has_value() && known->kind != Kind::kAny) {
    if (std::string_view field = SaidOf(s, *known);
        SaidOf(s, address) == kEntry && IsOfEntry(field)) {
      Say(std::string(field), lvalue);
    }
    return *known;
  }
  if (SaidOf(s, address) == kEntry) {
    std::string name = NameOfLvalue(lvalue);
    Val v = MadeOf(s,
                   name == "fuse_entry_out.nodeid"
                       ? std::string(kNodeid)
                       : absl::StrCat(kOfEntry, address.n, ":", width),
                   lvalue);
    s.Put(cell, width, v);
    return v;
  }
  return LoadOther(s, address, lvalue);
}

Val LookupRunner::LoadOther(State &s, const Val &address,
                            const Expr *absl_nonnull lvalue) const {
  std::string name = NameOfLvalue(lvalue);
  if (absl::StartsWith(name, "fuse_conn.") && !known_.IsStored(name) &&
      !known_.StoresConnection() && IsBit(lvalue)) {
    return Val::Int(0);
  }
  if (name == "fuse_inode.nodeid") {
    return s.New(
        {.from = PathCell{address.base, 0}, .field = std::string(kNodeidOf)});
  }
  if (name == "fuse_inode.nlookup") {
    return s.New({.field = std::string(kCount)});
  }
  return s.New();
}

void LookupRunner::StoreCount(State &s, const Val &address, const Val &v) {
  std::string_view was = SaidOf(s, v);
  if (SaidOf(s, address) != kInode || (was != kMore && was != kLess)) {
    Refuse("it counts lookups of an inode that is not known for the entry's");
  } else if (was == kMore) {
    Ended(s, kCounted);
  } else {
    Log log = LogOf(s);
    if (log.erase(kCounted) == 0) {
      Refuse("it takes back a lookup that it did not count");
    }
    SetLog(s, log);
  }
}

void LookupRunner::Store(State &s, const Val &address, Val v,
                         const Expr *absl_nonnull lvalue) {
  if (address.kind != Kind::kPointer && address.kind != Kind::kWithin) {
    s.DropShared();
    return;
  }
  std::string name = NameOfLvalue(lvalue);
  if (name == "fuse_inode.nlookup") {
    StoreCount(s, address, v);
    return;  // what it is now is of no use
  }
  if (name == "fuse_forget_one.nlookup") {
    bool one = v.kind == Kind::kInt && v.n == 1;
    if (!one || !HasNodeid(s, StructAt(address, lvalue), StructOf(lvalue))) {
      Refuse("it forgets another node than the entry's, or not one lookup");
    }
    Ended(s, kQueued);
  }
  if (!s.IsLocal(address.base)) {
    s.EraseCells([&](const auto &cell) {
      int base = cell.first.first;
      return base != address.base && s.IsShared(base);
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

void LookupRunner::Assigning(State &s, const BinaryOperator *absl_nonnull e,
                             const Val &v) {
  if (AsksForEntry(e)) {
    if (v.kind != Kind::kPointer || v.n != 0) {
      Refuse("the entry of a reply goes to what is not known");
      return;
    }
    s.bases.at(v.base).field = kWillBe;
  }
}

void LookupRunner::GiveOthers(State &s, const std::vector<Val> &given) {
  // Nobody stores in a reply; and who stores in a request what is asked of it
  // is run (Known::FillsRequest).
  auto stays = [&](int base) {
    const std::string &field = s.bases.at(base).field;
    return field == kEntry || field == kRequest || field == kWillBe;
  };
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

std::optional<Val> LookupRunner::Added(State &s, clang::BinaryOperatorKind op,
                                       const Val &left, const Val &right) {
  if (SaidOf(s, left) != kCount || right.kind != Kind::kInt || right.n != 1) {
    return std::nullopt;
  }
  return s.New({.field = std::string(op == clang::BO_Add ? kMore : kLess)});
}

Val LookupRunner::Narrowed(State &s, const Val &v) {
  // The number of an error fits any, and so does the length of a reply.
  if (v.kind == Kind::kError || SaidOf(s, v) == kBytes) {
    return v;
  }
  return IsOfEntry(SaidOf(s, v))
             ? s.New({.field = absl::StrCat(SaidOf(s, v), ",narrow")})
             : Val{};
}

std::optional<Val> LookupRunner::Ordered(State &s,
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

Val LookupRunner::Computed(State &s, const BinaryOperator *absl_nonnull e,
                           const Val &v, const Val &left, const Val &right) {
  if (v.kind != Kind::kAny) {
    return v;
  }
  Val made = Made(s, e->getOpcodeStr().str(), {left, right}, e,
                  /*same_again=*/true);
  if (made.kind != Kind::kPointer || !e->isEqualityOp()) {
    return made;
  }
  // Whether an inode has the entry's nodeid.
  for (auto [one, other] : {std::pair(left, right), std::pair(right, left)}) {
    if (SaidOf(s, one) == kNodeid && SaidOf(s, other) == kNodeidOf) {
      s.bases.at(made.base).from = s.bases.at(other.base).from;
      s.bases.at(made.base).empty = e->getOpcode() == clang::BO_NE;
    }
  }
  return made;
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

void LookupRunner::Learned(State &s, const Val &v, bool nonzero) {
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
  if (!IsOfEntry(b.field)) {
    return;
  }
  if (b.from.has_value() && is != b.empty) {
    s.bases.at(b.from->first).field = kInode;
  }
  std::string learned =
      absl::StrCat(std::string(1, is ? kTrue : kFalse), b.field);
  Log log = LogOf(s);
  log.erase(Opposite(learned));  // of what may be another each time
  log.insert(std::move(learned));
  SetLog(s, log);
}

// --- Calls.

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
  std::string_view said = SaidOf(s, v);
  return said == kInode || said == kNoError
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
  // An error comes back as it is (fs/dcache.c).
  if (name == "d_splice_alias" && IsError(v)) {
    return Val{.kind = Kind::kError};
  }
  return name == "IS_ERR" ? std::optional(IsErr(s, v)) : std::nullopt;
}

std::optional<Val> LookupRunner::Named(State &s, std::string_view name,
                                       const std::vector<Val> &given) const {
  if (given.empty()) {
    return std::nullopt;
  }
  if (name == "__builtin_expect") {
    return given[0];
  }
  if (std::optional<Val> v = OfErrors(s, name, given[0])) {
    return v;
  }
  // Its last argument is where the nodeid is.
  if (name == "iget5_locked") {
    std::optional<Val> number;
    if (given.back().kind == Kind::kPointer) {
      number = s.Held({given.back().base, given.back().n}, kNumberBits);
    }
    s.DropShared();
    bool its = !reply_ || SaidOf(s, number.value_or(Val{})) == kNodeid;
    return s.New({.field = std::string(its ? kInode : kNoError)});
  }
  if (name == "new_inode") {
    s.DropShared();
    return s.New({.field = std::string(kNoError)});
  }
  return std::nullopt;
}

// A request that is sent.
struct Request {
  Val at = {};
  const clang::RecordDecl *absl_nonnull args;  // struct fuse_args

  // What its field `name` has.
  Val Held(const State &s, std::string_view name) const {
    const clang::FieldDecl *field = FieldNamed(args, name);
    return field == nullptr
               ? Val::Int(0)  // of a kernel that has none
               : s.Held({at.base, at.n + PlaceOf(field)}, WidthOf(field))
                     .value_or(Val{});
  }
};

// The request that `e` is given, `given` being its arguments.
std::optional<Request> RequestOf(const CallExpr *absl_nonnull e,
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
             ? std::optional(Request{.at = at, .args = args})
             : std::nullopt;
}

// Where the entry of its reply is to be stored; none when it has none.
std::optional<int> EntryOf(const State &s, const Request &request) {
  std::optional<int> entry;
  for (const auto &[cell, v] : s.CellsOf(request.at.base)) {
    if (SaidOf(s, v) == kWillBe || SaidOf(s, v) == kEntry) {
      entry = v.base;
    }
  }
  return entry;
}

LookupRunner::Outcomes LookupRunner::Send(State s,
                                          const CallExpr *absl_nonnull e,
                                          const std::vector<Val> &given) {
  std::optional<Request> request = RequestOf(e, given);
  if (!request.has_value()) {
    Refuse("it sends what is not known");
    return {};
  }
  if (known_.IsForget(request->Held(s, "opcode"))) {
    if (!IsForgetOfEntry(s, request->at, request->args)) {
      Refuse("it forgets another node than the entry's, or not one lookup");
    }
    Ended(s, kAsked);
  }
  std::optional<int> entry = EntryOf(s, *request);
  Val varies = request->Held(s, "out_argvar");
  GiveOthers(s, given);
  if (!entry.has_value()) {
    Val returned = s.New();
    return One(std::move(s), returned);
  }
  Outcomes out = One(s, {.kind = Kind::kError});
  if (LogOf(s).contains(kAnswered)) {
    Refuse("it asks for a second entry");
  }
  Begin(s, *entry);
  Val returned = varies.kind == Kind::kInt && varies.n != 0
                     ? s.New({.field = std::string(kBytes)})
                     : Val::Int(0);
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

LookupRunner::Outcomes LookupRunner::Call(State s,
                                          const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const FunctionDecl *callee = e->getDirectCallee();
  std::string name(callee == nullptr ? "" : NameOf(callee));
  if (known_.Sends(name)) {
    return Send(std::move(s), e, given);
  }
  if (std::optional<Val> v = Named(s, name, given)) {
    return One(std::move(s), *v);
  }
  const FuseFunction *ours = known_.program().Ours(callee);
  bool pure = ours != nullptr && known_.IsPure(*ours);
  if (pure && absl::c_none_of(
                  given, [&](const Val &v) { return KeyOf(s, v).empty(); })) {
    Val v = Made(s, name, given, e, /*same_again=*/true);
    if (v.kind != Kind::kAny) {
      return One(std::move(s), v);
    }
  }
  bool request = absl::c_any_of(e->arguments(), [](const Expr *absl_nonnull a) {
    return IsRecord(a->getType(), "fuse_args");
  });
  if (ours != nullptr && (known_.Counts(*ours) || known_.IsStraight(*ours) ||
                          (request && known_.FillsRequest(*ours)))) {
    return Run(ours->decl, given, std::move(s));
  }
  Val made;
  if (!name.empty() && ours == nullptr) {
    made = Made(s, name, given, e, /*same_again=*/false);
  }
  GiveOthers(s, given);
  Val returned = made.kind == Kind::kAny ? s.New() : made;
  return One(std::move(s), returned);
}

void LookupRunner::Follow(const FuseFunction &f) {
  State s;
  if (!reply_) {
    Note(s, kAnswered);
  }
  std::vector<Val> arguments;
  for (const clang::ParmVarDecl *parameter : f.decl->parameters()) {
    // Of a request that it is given nobody else has it yet.
    bool request = IsRecord(parameter->getType(), "fuse_args");
    arguments.push_back(
        s.New({.nonzero = request,
               .own = request,
               .field = request ? std::string(kRequest) : std::string()}));
  }
  for (const Outcome &end : Run(f.decl, arguments, std::move(s))) {
    Settle(end.state, /*last=*/true);
  }
}

// ---- The rows ----

// Whether no path of `counted` learned all of `learned`, as each learned the
// opposite of one of them.
bool Excludes(const Log &learned, const std::vector<const Fate *> &counted) {
  return absl::c_all_of(counted, [&](const Fate *absl_nonnull one) {
    return absl::c_any_of(learned, [&](const std::string &each) {
      return absl::c_binary_search(one->log, Opposite(each));
    });
  });
}

// The least of `learned` that excludes every path of `counted`; none when all
// of it does not.
std::optional<Log> LeastOf(const Log &learned,
                           const std::vector<const Fate *> &counted) {
  if (!Excludes(learned, counted)) {
    return std::nullopt;
  }
  for (const std::string &one : learned) {
    if (Excludes({one}, counted)) {
      return Log{one};
    }
  }
  Log least = learned;
  for (const std::string &one : learned) {
    Log less = least;
    less.erase(one);
    if (Excludes(less, counted)) {
      least = std::move(less);
    }
  }
  return least;
}

// How the kernel writes all of `learned`.
std::string TextOfAll(const LookupRunner &runner, const Log &learned,
                      std::string_view between) {
  return absl::StrJoin(
      learned, between,
      [&](std::string *absl_nonnull out, const std::string &each) {
        absl::StrAppend(out, runner.TextOf(each));
      });
}

// What was learned of the entries that are not counted, and whether one came
// after such; a refusal in `why`.
absl::btree_map<std::string, bool> LearnedOfNone(
    const LookupRunner &runner, const std::vector<const Fate *> &counted,
    std::string &why) {
  absl::btree_map<std::string, bool> none;
  for (const Fate &one : runner.fates()) {
    if (absl::c_any_of(one.log, IsEnd)) {
      continue;
    }
    Log learned;
    absl::c_copy_if(one.log, std::inserter(learned, learned.end()), IsLearned);
    std::optional<Log> least = LeastOf(learned, counted);
    if (!least.has_value()) {
      why = absl::StrCat(
          "it counts no lookup of an entry, and has asked nothing of it that "
          "says so: ",
          TextOfAll(runner, learned, ", "));
      return {};
    }
    bool &goes_on = none[TextOfAll(runner, *least, " and ")];
    goes_on = goes_on || !one.last;
  }
  return none;
}

// Which entries that `runner` was given are not counted; a refusal in `why`.
std::string Uncounted(const LookupRunner &runner, std::string &why) {
  std::vector<const Fate *> counted;
  Log forgets;
  for (const Fate &one : runner.fates()) {
    if (auto end = absl::c_find_if(one.log, IsEnd); end != one.log.end()) {
      counted.push_back(&one);
      if (*end != kCounted) {
        forgets.insert(end->substr(1));
      }
    }
  }
  if (counted.empty()) {
    why = "it counts none";
    return "";
  }
  std::string text = "one";
  bool stream =
      absl::c_any_of(runner.fates(), [](const Fate &one) { return !one.last; });
  for (const auto &[learned, goes_on] : LearnedOfNone(runner, counted, why)) {
    absl::StrAppend(&text,
                    stream && !goes_on ? "; none, nor of those after it, if "
                                       : "; none if ",
                    learned);
  }
  return absl::StrCat(
      text, " | forgets=", forgets.empty() ? "-" : absl::StrJoin(forgets, ","));
}

// Whether `f` reads which node an entry in a reply is.
bool ReadsEntry(const FuseFunction &f) {
  return absl::c_any_of(f.stmts, [](const Stmt *absl_nonnull s) {
    const auto *cast = llvm::dyn_cast<clang::CastExpr>(s);
    return cast != nullptr && cast->getCastKind() == clang::CK_LValueToRValue &&
           NameOfLvalue(cast->getSubExpr()) == "fuse_entry_out.nodeid";
  });
}

std::string Refusal(std::string_view kernel, const FuseFunction &f,
                    std::string_view why) {
  return absl::StrCat(kernel, " ", f.where,
                      " not derived: which lookups it counts: ", why);
}

// The row of `f`, which has replies.
std::string ReplyRow(std::string_view kernel, const FuseFunction &f,
                     const Known &known, const Askers &askers) {
  LookupRunner runner(known, /*reply=*/true);
  runner.Follow(f);
  std::string why = runner.why();
  std::string text = why.empty() ? Uncounted(runner, why) : "";
  return why.empty()
             ? absl::StrCat(kernel, " lookup ", f.where, " | ", text,
                            " | for=", absl::StrJoin(askers.For(f.where), ", "))
             : Refusal(kernel, f, why);
}

// What `call`, of a function by its name, gives the parameter `name`; null when
// there is none.
const Expr *absl_nullable Given(const CallExpr *absl_nonnull call,
                                std::string_view name) {
  for (const clang::ParmVarDecl *parameter :
       call->getDirectCallee()->parameters()) {
    if (std::string_view(parameter->getName()) == name) {
      return call->getArg(parameter->getFunctionScopeIndex());
    }
  }
  return nullptr;
}

// Whether `f` stores in `field`.
bool HasStoreOf(const FuseFunction &f, std::string_view field) {
  return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    return NameStoredIn(s) == field;
  });
}

// Whether all that `f` does to the lookups of an inode is that a new one starts
// with none.
bool StartsOnly(const FuseFunction &f, const Askers &askers) {
  constexpr std::string_view kNew = "fuse_super_operations.alloc_inode";
  return absl::c_all_of(askers.For(f.where),
                        [&](const std::string &by) { return by == kNew; }) &&
         absl::c_all_of(f.stmts, [&](const Stmt *absl_nonnull s) {
           const BinaryOperator *assign = AssignmentOf(s);
           return NameStoredIn(s) != "fuse_inode.nlookup" ||
                  (assign != nullptr &&
                   assign->getOpcode() == clang::BO_Assign &&
                   ConstantOf(assign->getRHS(), f.decl->getASTContext()) == 0);
         });
}

bool HasParameter(const FuseFunction &f, std::string_view name) {
  return absl::c_any_of(f.decl->parameters(),
                        [&](const clang::ParmVarDecl *absl_nonnull one) {
                          return std::string_view(one->getName()) == name;
                        });
}

// Which node `f` looks up itself, by a call of what counts lookups.
std::optional<std::string> LookedUp(const FuseFunction &f,
                                    const FuseProgram &program) {
  std::optional<std::string> looked;
  for (const Stmt *s : f.stmts) {
    const FuseFunction *callee = program.Ours(CalleeOf(s));
    if (callee == nullptr || !HasStoreOf(*callee, "fuse_inode.nlookup")) {
      continue;
    }
    if (const Expr *node = Given(llvm::cast<CallExpr>(s), "nodeid")) {
      looked = WrittenAs(*node, f.decl->getASTContext());
    }
  }
  return looked;
}

// The rows of the FORGETs that `f` sends.
void AddForgets(std::string_view kernel, const FuseFunction &f,
                const FuseProgram &program, const ErrorNames &errors,
                std::vector<std::string> &rows) {
  const ASTContext &context = f.decl->getASTContext();
  if (HasStoreOf(f, "fuse_forget_one.nlookup") &&
      !(HasParameter(f, "nodeid") && HasParameter(f, "nlookup"))) {
    rows.push_back(Refusal(
        kernel, f, "it forgets a node that no `nodeid` and `nlookup` say"));
  }
  for (const Stmt *s : f.stmts) {
    const FuseFunction *callee = program.Ours(CalleeOf(s));
    if (callee == nullptr || !HasStoreOf(*callee, "fuse_forget_one.nlookup")) {
      continue;
    }
    const auto *call = llvm::cast<CallExpr>(s);
    const Expr *node = Given(call, "nodeid");
    const Expr *lookups = Given(call, "nlookup");
    if (node == nullptr || lookups == nullptr) {
      continue;  // the row of `callee` is a refusal
    }
    absl::btree_set<std::string> asked;
    for (const Expr *each : Paths(f, errors).Deciding(call)) {
      asked.insert(WrittenAs(*each, context));
    }
    rows.push_back(absl::StrCat(
        kernel, " forget ", f.where, " | ", WrittenAs(*node, context), " | ",
        WrittenAs(*lookups, context), " | after asking ",
        asked.empty() ? "nothing" : absl::StrJoin(asked, ", ")));
  }
}

// The rows of `f`, which has no reply and is run with none that has: the
// inodes that it looks up itself, and the FORGETs that it sends.
void AddOthers(std::string_view kernel, const FuseFunction &f,
               const Known &known, const Askers &askers,
               const ErrorNames &errors, std::vector<std::string> &rows) {
  AddForgets(kernel, f, known.program(), errors, rows);
  std::optional<std::string> looked = LookedUp(f, known.program());
  if (!looked.has_value()) {
    if (HasStoreOf(f, "fuse_inode.nlookup") && !StartsOnly(f, askers)) {
      rows.push_back(
          Refusal(kernel, f, "it changes how many lookups an inode has"));
    }
    return;
  }
  LookupRunner runner(known, /*reply=*/false);
  runner.Follow(f);
  if (!runner.why().empty()) {
    rows.push_back(Refusal(kernel, f, runner.why()));
    return;
  }
  bool counts = absl::c_any_of(runner.fates(), [](const Fate &one) {
    return absl::c_linear_search(one.log, kCounted);
  });
  rows.push_back(absl::StrCat(kernel, " lookup ", f.where, " | ",
                              counts ? "one" : "none", " of ", *looked,
                              ", which no reply has"));
}

}  // namespace

std::vector<std::string> LookupRows(std::string_view kernel,
                                    std::span<clang::ASTContext *const> units,
                                    std::string_view root,
                                    std::span<const std::string> requests,
                                    std::span<const Opcode> opcodes) {
  FuseProgram program(units, root);
  Known known(program, requests, opcodes);
  Askers askers(program, requests, opcodes);
  std::vector<const FuseFunction *> readers;
  for (const auto &f : program.functions()) {
    if (ReadsEntry(*f)) {
      readers.push_back(f.get());
    }
  }
  // Those that another calls are run with that.
  std::erase_if(readers, [&](const FuseFunction *absl_nonnull f) {
    return absl::c_any_of(readers, [&](const FuseFunction *absl_nonnull other) {
      return other != f && program.LedToBy(*other).contains(f);
    });
  });
  std::vector<std::string> rows;
  absl::flat_hash_set<const FuseFunction *> run;
  for (const FuseFunction *f : readers) {
    run.merge(program.LedToBy(*f));
    rows.push_back(ReplyRow(kernel, *f, known, askers));
  }
  ErrorNames errors(units);
  for (const auto &f : program.functions()) {
    if (known.Counts(*f) && !run.contains(f.get())) {
      AddOthers(kernel, *f, known, askers, errors, rows);
    }
  }
  absl::c_sort(rows);
  return rows;
}

}  // namespace dcfs
