// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/lookups.h"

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
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/reply_runner.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"

// What is taken for granted of the kernel, and of no function of fs/fuse:
// - iget5_locked and new_inode return an inode or null, and the first one that
//   fs/fuse's callbacks, which compare and store the nodeid, take for that of
//   the number it is given;
// - d_splice_alias returns an error that it is given;
// - what reply_runner.cc does.
namespace dcfs {
namespace {

using clang::ASTContext;
using clang::BinaryOperator;
using clang::CallExpr;
using clang::Expr;
using clang::Stmt;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

// ---- What a base is (PathBase::field) ----

// An inode with the nodeid of the entry:
constexpr std::string_view kInode = "no error, its inode";
// The nodeid of the inode at `from`:
constexpr std::string_view kNodeidOf = "a nodeid";
// The lookups of an inode, and one more and one less:
constexpr std::string_view kCount = "nlookup";
constexpr std::string_view kMore = "nlookup + 1";
constexpr std::string_view kLess = "nlookup - 1";

// ---- What a path did ----

// It counted the entry:
constexpr std::string_view kCounted = "+counted";
// It sent a FORGET of one, by the queue that is for them, or as any request:
constexpr std::string_view kQueued = "+queue";
constexpr std::string_view kAsked = "+request";
constexpr std::string_view kTwice =
    "it counts one entry twice, or forgets one that it counted";

// Whether `f` itself may count or forget a lookup, or ask for an entry.
bool CountsItself(const FuseFunction &f) {
  return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    std::string name = NameStoredIn(s);
    return name == "fuse_inode.nlookup" || name == "fuse_forget_one.nlookup" ||
           name == "fuse_forget_in.nlookup" || AskedBy(s) == "fuse_entry_out";
  });
}

// Whether the field `nodeid` of the struct at `at`, a `record`, has the entry's
// nodeid.
bool HasNodeid(const State &s, const Val &at,
               const clang::RecordDecl *absl_nullable record) {
  Val held = HeldIn(s, at, record, "nodeid");
  return held.kind == Kind::kPointer && held.n == 0 &&
         SaidOf(s, held) == kNodeid;
}

class LookupRunner : public ReplyRunner {
 public:
  // Where not `reply`, what is run has no reply, and looks up one inode of its
  // own: that is the entry then.
  LookupRunner(const ReplyFunctions &known, bool reply)
      : ReplyRunner(known, reply) {}

 protected:
  std::optional<Val> Loaded(State &s, const Val &address,
                            std::string_view name) override;
  bool Stored(State &s, const Val &address, const Val &v,
              const Expr *absl_nonnull lvalue, std::string_view name) override;
  void Sent(State &s, const ReplyRequest &request) override;
  std::optional<Outcomes> Named(State &s, std::string_view name,
                                const CallExpr *absl_nonnull call,
                                const std::vector<Val> &given) override;
  void Begin(State &s,
             const absl::btree_map<int, std::string> &structs) override;
  std::optional<Val> Added(State &s, clang::BinaryOperatorKind op,
                           const Val &left, const Val &right) override;
  Val Computed(State &s, const BinaryOperator *absl_nonnull e, const Val &v,
               const Val &left, const Val &right) override;
  void Learned(State &s, const Val &v, bool nonzero) override;

 private:
  void StoreCount(State &s, const Val &address, const Val &v);
};

void LookupRunner::Begin(State &s,
                         const absl::btree_map<int, std::string> &structs) {
  for (auto &[id, b] : s.bases) {
    if (b.field == kInode) {
      b.field.clear();
    }
  }
  ReplyRunner::Begin(s, structs);
}

// --- Memory.

std::optional<Val> LookupRunner::Loaded(State &s, const Val &address,
                                        std::string_view name) {
  if (name == "fuse_inode.nodeid") {
    return s.New(
        {.from = PathCell{address.base, 0}, .field = std::string(kNodeidOf)});
  }
  if (name == "fuse_inode.nlookup") {
    return s.New({.field = std::string(kCount)});
  }
  return std::nullopt;
}

void LookupRunner::StoreCount(State &s, const Val &address, const Val &v) {
  std::string_view was = SaidOf(s, v);
  if (SaidOf(s, address) != kInode || (was != kMore && was != kLess)) {
    Refuse("it counts lookups of an inode that is not known for the entry's");
  } else if (was == kMore) {
    Ended(s, kCounted, kTwice);
  } else {
    PathLog log = LogOf(s);
    if (log.erase(kCounted) == 0) {
      Refuse("it takes back a lookup that it did not count");
    }
    SetLog(s, log);
  }
}

bool LookupRunner::Stored(State &s, const Val &address, const Val &v,
                          const Expr *absl_nonnull lvalue,
                          std::string_view name) {
  if (name == "fuse_inode.nlookup") {
    StoreCount(s, address, v);
    return true;  // what it is now is of no use
  }
  if (name == "fuse_forget_one.nlookup") {
    bool one = v.kind == Kind::kInt && v.n == 1;
    if (!one || !HasNodeid(s, StructAt(address, lvalue), StructOf(lvalue))) {
      Refuse("it forgets another node than the entry's, or not one lookup");
    }
    Ended(s, kQueued, kTwice);
  }
  return false;
}

// --- Values.

std::optional<Val> LookupRunner::Added(State &s, clang::BinaryOperatorKind op,
                                       const Val &left, const Val &right) {
  if (SaidOf(s, left) != kCount || right.kind != Kind::kInt || right.n != 1) {
    return std::nullopt;
  }
  return s.New({.field = std::string(op == clang::BO_Add ? kMore : kLess)});
}

Val LookupRunner::Computed(State &s, const BinaryOperator *absl_nonnull e,
                           const Val &v, const Val &left, const Val &right) {
  Val made = ReplyRunner::Computed(s, e, v, left, right);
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

void LookupRunner::Learned(State &s, const Val &v, bool nonzero) {
  ReplyRunner::Learned(s, v, nonzero);
  if ((v.kind != Kind::kPointer && v.kind != Kind::kTruth) || v.n != 0) {
    return;
  }
  PathBase b = s.bases.at(v.base);
  if (IsOfReply(b.field) && b.from.has_value() &&
      (nonzero != v.negated) != b.empty) {
    s.bases.at(b.from->first).field = kInode;
  }
}

// --- Calls.

void LookupRunner::Sent(State &s, const ReplyRequest &request) {
  if (known().OpcodeOf(request.Held(s, "opcode")) != "FUSE_FORGET") {
    return;
  }
  // Its argument, struct fuse_forget_in, has the number alone.
  Val number = request.Argument(s, kNumberBits);
  if (!HasNodeid(s, request.at, request.args) || number.kind != Kind::kInt ||
      number.n != 1) {
    Refuse("it forgets another node than the entry's, or not one lookup");
  }
  Ended(s, kAsked, kTwice);
}

std::optional<LookupRunner::Outcomes> LookupRunner::Named(
    State &s, std::string_view name, const CallExpr *absl_nonnull /*call*/,
    const std::vector<Val> &given) {
  // An error comes back as it is (fs/dcache.c).
  if (name == "d_splice_alias" && given[0].kind == Kind::kError) {
    return One(std::move(s), given[0]);
  }
  // Its last argument is where the nodeid is.
  if (name == "iget5_locked") {
    std::optional<Val> number;
    if (given.back().kind == Kind::kPointer) {
      number = s.Held({given.back().base, given.back().n}, kNumberBits);
    }
    s.DropShared();
    bool its = !reply() || SaidOf(s, number.value_or(Val{})) == kNodeid;
    Val inode = s.New({.field = std::string(its ? kInode : kNoError)});
    return One(std::move(s), inode);
  }
  if (name == "new_inode") {
    s.DropShared();
    Val inode = s.New({.field = std::string(kNoError)});
    return One(std::move(s), inode);
  }
  return std::nullopt;
}

// ---- The rows ----

// Which entries that `runner` was given are not counted; a refusal in `why`.
std::string Uncounted(const LookupRunner &runner, std::string &why) {
  PathLog forgets = runner.Ends();
  if (forgets.empty()) {
    why = "it counts none";
    return "";
  }
  forgets.erase(std::string(kCounted.substr(1)));
  std::string learned;
  std::optional<std::string> none = runner.Unended(learned);
  if (!none.has_value()) {
    why = absl::StrCat(
        "it counts no lookup of an entry, and has asked nothing of it that "
        "says so: ",
        learned);
    return "";
  }
  return absl::StrCat("one", *none, " | forgets=",
                      forgets.empty() ? "-" : absl::StrJoin(forgets, ","));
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
                     const ReplyFunctions &known, const Askers &askers) {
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

// Which nodes `f` looks up itself, by each call of what counts lookups.
std::vector<std::string> LookedUp(const FuseFunction &f,
                                  const FuseProgram &program) {
  std::vector<std::string> looked;
  for (const Stmt *s : f.stmts) {
    const FuseFunction *callee = program.Ours(CalleeOf(s));
    if (callee == nullptr || !HasStoreOf(*callee, "fuse_inode.nlookup")) {
      continue;
    }
    if (const Expr *node = Given(llvm::cast<CallExpr>(s), "nodeid")) {
      looked.push_back(WrittenAs(*node, f.decl->getASTContext()));
    }
  }
  return looked;
}

// The rows of the FORGETs that `f` sends.
void AddForgets(std::string_view kernel, const FuseFunction &f,
                const FuseProgram &program, AllPaths &paths,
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
    for (const Expr *each : paths.Of(f).Deciding(call)) {
      asked.insert(WrittenAs(*each, context));
    }
    rows.push_back(absl::StrCat(
        kernel, " forget ", f.where, " | ", WrittenAs(*node, context), " | ",
        WrittenAs(*lookups, context), " | after asking ",
        asked.empty() ? "nothing" : absl::StrJoin(asked, ", ")));
  }
}

// The rows of `f`, which has no reply and is run with none that has: the
// inodes that it looks up itself, and the FORGETs that it sends. `run` are
// those that are run with one that has a reply.
void AddOthers(std::string_view kernel, const FuseFunction &f,
               const ReplyFunctions &known, const Askers &askers,
               const absl::flat_hash_set<const FuseFunction *> &run,
               AllPaths &paths, std::vector<std::string> &rows) {
  AddForgets(kernel, f, known.program(), paths, rows);
  for (const Stmt *s : f.stmts) {
    const FuseFunction *callee = known.program().Ours(CalleeOf(s));
    // Any other has a row or a refusal of its own.
    if (run.contains(callee) && HasStoreOf(*callee, "fuse_inode.nlookup") &&
        Given(llvm::cast<CallExpr>(s), "nodeid") == nullptr) {
      rows.push_back(
          Refusal(kernel, f,
                  absl::StrCat("it calls ", NameOf(callee->decl),
                               ", which counts one that no `nodeid` says")));
      return;
    }
  }
  std::vector<std::string> looked = LookedUp(f, known.program());
  if (looked.size() > 1) {
    rows.push_back(Refusal(kernel, f,
                           absl::StrCat("it looks up more than one node: ",
                                        absl::StrJoin(looked, ", "))));
    return;
  }
  if (looked.empty()) {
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
  bool counts = runner.Ends().contains(kCounted.substr(1));
  rows.push_back(absl::StrCat(kernel, " lookup ", f.where, " | ",
                              counts ? "one" : "none", " of ", looked.front(),
                              ", which no reply has"));
}

}  // namespace

std::vector<std::string> LookupRows(std::string_view kernel,
                                    std::span<clang::ASTContext *const> units,
                                    std::string_view root,
                                    std::span<const std::string> requests,
                                    std::span<const Opcode> opcodes) {
  FuseProgram program(units, root);
  ReplyFunctions known(program, requests, opcodes, CountsItself);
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
  AllPaths paths(program, errors);
  for (const auto &f : program.functions()) {
    if (known.Matters(*f) && !run.contains(f.get())) {
      AddOthers(kernel, *f, known, askers, run, paths, rows);
    }
  }
  absl::c_sort(rows);
  return rows;
}

}  // namespace dcfs
