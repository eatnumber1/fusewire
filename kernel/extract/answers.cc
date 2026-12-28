// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/answers.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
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
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_runner.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::CallExpr;
using clang::Expr;
using clang::FunctionDecl;
using clang::VarDecl;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;
using FunctionSet = absl::flat_hash_set<const FuseFunction *>;

// As in references.h: one that no kernel comes near.
constexpr int kMaxSteps = 1'000'000;

// Bits of a request's flags (fuse_dev_i.h, enum fuse_req_flag): it has an
// answer; it was given to the daemon, and waits for one; who sent it was
// interrupted.
constexpr std::string_view kIsReply = "FR_ISREPLY";
constexpr std::string_view kSent = "FR_SENT";
constexpr std::string_view kInterrupted = "FR_INTERRUPTED";

constexpr std::string_view kFlags = "fuse_req.flags";
constexpr std::string_view kNoReply = "fuse_args.noreply";
constexpr std::string_view kSendRequest = "fuse_iqueue_ops.send_req";
constexpr std::string_view kSendInterrupt = "fuse_iqueue_ops.send_interrupt";

// The list of what a daemon was given, in which its answer finds the request.
constexpr std::string_view kProcessing = "fuse_pqueue.processing";

// What is loaded that a runner knows again: that list, and what is in it.
constexpr std::string_view kList = "the list";
constexpr std::string_view kInList = "in the list";

// What a function does to a request, for why it is not derived.
constexpr std::string_view kInterrupts = "interrupts";
constexpr std::string_view kReplies = "says of the answer of";

// ---- What a call is, as it is written ----

// The field that `e`, or the memory that it is the address of, is; empty when
// it is none.
std::string FieldAt(const Expr *absl_nonnull e) {
  const Expr *addressed = AddressedBy(e->IgnoreParenCasts());
  return addressed == nullptr ? "" : NameOfLvalue(addressed);
}

// A function that changes or asks one bit.
struct BitOp {
  std::string bit = {};  // the enumerator's name
  int64_t number = 0;    // its value
  bool asks = false;
  std::optional<bool> to = std::nullopt;  // what it is from then on
};

// What `name` does, whatever the header that it is of puts before and after it;
// nothing when that is not known.
std::optional<BitOp> BitOpOf(std::string_view name) {
  for (std::string_view before : {"generic", "const", "arch"}) {
    absl::ConsumePrefix(&name, before);
  }
  name.remove_prefix(std::min(name.find_first_not_of('_'), name.size()));
  for (std::string_view after : {"_acquire", "_lock", "_unlock"}) {
    absl::ConsumeSuffix(&name, after);
  }
  if (name == "set_bit") return BitOp{.to = true};
  if (name == "clear_bit") return BitOp{.to = false};
  if (name == "test_bit") return BitOp{.asks = true};
  if (name == "test_and_set_bit") return BitOp{.asks = true, .to = true};
  if (name == "test_and_clear_bit") return BitOp{.asks = true, .to = false};
  return std::nullopt;
}

// What `call` does to a request's flags, when it is a function of a bit that is
// known there.
std::optional<BitOp> FlagOp(const CallExpr *absl_nonnull call,
                            const clang::ASTContext &context) {
  const FunctionDecl *callee = call->getDirectCallee();
  if (callee == nullptr || call->getNumArgs() != 2 ||
      FieldAt(call->getArg(1)) != kFlags) {
    return std::nullopt;
  }
  const auto *named =
      llvm::dyn_cast<clang::DeclRefExpr>(call->getArg(0)->IgnoreParenCasts());
  std::optional<BitOp> op = BitOpOf(NameOf(callee));
  std::optional<int64_t> number = ConstantOf(call->getArg(0), context);
  if (!op.has_value() || named == nullptr || !number.has_value()) {
    return std::nullopt;
  }
  op->bit = named->getDecl()->getName();
  op->number = *number;
  return op;
}

// The part of `s`, itself no function of a bit, in which a request's flags are
// named and neither changed nor asked: what bitops.h asks of their address and
// of whether the compiler knows them. Null for none.
const Expr *absl_nullable HarmlessPart(const clang::Stmt *absl_nonnull s) {
  const FunctionDecl *callee = CalleeOf(s);
  if (callee != nullptr && NameOf(callee) == "__builtin_constant_p") {
    return llvm::cast<CallExpr>(s)->getArg(0);
  }
  const auto *compared = llvm::dyn_cast<clang::BinaryOperator>(s);
  return compared != nullptr && compared->isEqualityOp() &&
                 FieldAt(compared->getLHS()) == kFlags
             ? compared->getLHS()
             : nullptr;
}

// Whether `call` puts `field` of a request in a list.
bool PutsInList(const CallExpr *absl_nonnull call, std::string_view field) {
  const FunctionDecl *callee = call->getDirectCallee();
  return callee != nullptr && call->getNumArgs() > 0 &&
         (NameOf(callee).starts_with("list_add") ||
          NameOf(callee).starts_with("list_move")) &&
         FieldAt(call->getArg(0)) == field;
}

// Whether `call` puts a request with what a daemon was given.
bool PutsWithGiven(const CallExpr *absl_nonnull call) {
  if (!PutsInList(call, "fuse_req.list") || call->getNumArgs() < 2) {
    return false;
  }
  Statements in;
  in.TraverseStmt(const_cast<Expr *>(call->getArg(1)));
  return absl::c_any_of(in.all, [](const clang::Stmt *absl_nonnull s) {
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
    return member != nullptr && NameOfField(FieldOf(member)) == kProcessing;
  });
}

// Whether `call` is by the pointer that `field` is.
bool IsBy(const CallExpr *absl_nonnull call, std::string_view field) {
  return call->getDirectCallee() == nullptr &&
         NameOfLvalue(call->getCallee()->IgnoreParenImpCasts()) == field;
}

// Whether `call` gives new memory that is 0 (kmem_cache_zalloc, slab.h).
bool GivesZeroed(const CallExpr *absl_nonnull call) {
  const FunctionDecl *callee = call->getDirectCallee();
  if (callee == nullptr || !NameOf(callee).starts_with("kmem_cache_alloc") ||
      call->getNumArgs() < 2) {
    return false;
  }
  Statements in;
  in.TraverseStmt(const_cast<Expr *>(call->getArg(1)));
  // The flags are put together by `|` alone.
  return absl::c_any_of(in.all,
                        [](const clang::Stmt *absl_nonnull s) {
                          const auto *e = llvm::dyn_cast<clang::DeclRefExpr>(s);
                          return e != nullptr &&
                                 e->getDecl()->getName() == "___GFP_ZERO_BIT";
                        }) &&
         absl::c_none_of(in.all, [](const clang::Stmt *absl_nonnull s) {
           const auto *e = llvm::dyn_cast<clang::UnaryOperator>(s);
           const auto *b = llvm::dyn_cast<clang::BinaryOperator>(s);
           return (e != nullptr && e->getOpcode() == clang::UO_Not) ||
                  (b != nullptr && b->getOpcode() != clang::BO_Or &&
                   b->getOpcode() != clang::BO_Shl);
         });
}

// ---- What a function does with a request, by its flags ----

// What to look for on the paths of a function.
enum class Event : uint8_t {
  kHandsOn,     // others are given the request
  kAwaits,      // FR_SENT is set, or it is put with what a daemon was given
  kAsks,        // send_interrupt is called
  kInterrupts,  // a request is put in the list of those to interrupt
};

// What is taken to be so when the function starts.
struct Assumed {
  std::optional<bool> noreply = std::nullopt;
  absl::flat_hash_map<std::string, bool> bits = {};
};

// Where in a request what is followed is.
struct Layout {
  int64_t flags = 0;
  int64_t list = 0;
  int64_t interrupts = 0;  // the entry in the list of those to interrupt
  absl::flat_hash_map<std::string, int64_t> bits = {};

  // Notes where the fields of a request are, whose flags are `field`.
  void Place(const clang::FieldDecl *absl_nonnull field) {
    flags = OffsetOf(field);
    if (const clang::FieldDecl *entry =
            FieldNamed(field->getParent(), "list")) {
      list = OffsetOf(entry);
    }
    if (const clang::FieldDecl *entry =
            FieldNamed(field->getParent(), "intr_entry")) {
      interrupts = OffsetOf(entry);
    }
  }
};

// The bits of a request when others are given it; nothing where a bit is not
// known.
struct Handed {
  std::optional<bool> reply;
  std::optional<bool> interrupted;
};

// What was found on the paths of a function.
struct Found {
  bool happened = false;  // what was looked for
  bool unsent = false;    // for one that no daemon may have been given
  std::vector<Handed> handed = {};
};

class FlagRunner : private PathRunner {
 public:
  FlagRunner(const FuseProgram &program, const Layout &layout,
             const FunctionSet &senders, Event event, Assumed assumed)
      : PathRunner(kMaxSteps, /*counts=*/false),
        program_(program),
        layout_(layout),
        senders_(senders),
        event_(event),
        assumed_(std::move(assumed)) {}

  // Runs `f`; false where it cannot be followed.
  bool Follow(const FuseFunction &f);
  const std::string &why() const { return why_; }
  const Found &found() const { return found_; }

 private:
  void Refuse(std::string_view why) override {
    why_ = absl::StrCat(NameOf(running_.back()), ": ", why);
  }
  bool Refused() const override { return !why_.empty(); }
  std::string WhereOf(const FunctionDecl *absl_nonnull f) const override {
    return std::string(NameOf(f));
  }

  Val Load(State &s, const Val &address,
           const Expr *absl_nonnull lvalue) override;
  void Store(State &s, const Val &address, Val v,
             const Expr *absl_nonnull lvalue) override;
  Outcomes Call(State s, const CallExpr *absl_nonnull e) override;
  void Assembly(State &s, const std::vector<Val> &given) override {
    s.Give(given);
  }
  void Cleanup(State & /*s*/) override {}

  // Whether what `f` calls may turn on, or do, what is looked for.
  bool Matters(const FuseFunction &f);
  bool MattersAlone(const FuseFunction &f) const;
  bool IsEvent(const CallExpr *absl_nonnull e) const;
  // Whether it matters where a request is from.
  bool AsksForSent() const { return assumed_.bits.contains(kSent); }
  // `bit`, which has `number`, of the request at `request`.
  Val BitOf(State &s, const Val &request, const std::string &bit,
            int64_t number) const;
  Val Change(State &s, const BitOp &op, const Val &flags);
  static Val Returned(State &s, const CallExpr *absl_nonnull e,
                      const std::vector<Val> &given);
  // Whether the request that `e` interrupts was given to a daemon.
  bool HasSent(State &s, const CallExpr *absl_nonnull e,
               const std::vector<Val> &given) const;
  // Others are given the request at `request`.
  void HandOn(State &s, const Val &request);

  const FuseProgram &program_;
  const Layout &layout_;
  const FunctionSet &senders_;
  Event event_;
  Assumed assumed_;
  std::string why_;
  Found found_;
  absl::flat_hash_map<const FuseFunction *, bool> matters_;
};

bool FlagRunner::IsEvent(const CallExpr *absl_nonnull e) const {
  if (event_ == Event::kHandsOn) {
    return IsBy(e, kSendRequest) || PutsInList(e, "fuse_req.list");
  }
  if (event_ == Event::kAwaits) {
    std::optional<BitOp> op = FlagOp(e, Context());
    return PutsWithGiven(e) ||
           (op.has_value() && op->bit == kSent && op->to == true);
  }
  if (event_ == Event::kAsks) {
    return IsBy(e, kSendInterrupt) ||
           senders_.contains(program_.Ours(e->getDirectCallee()));
  }
  return PutsInList(e, "fuse_req.intr_entry");
}

bool FlagRunner::MattersAlone(const FuseFunction &f) const {
  return absl::c_any_of(f.stmts, [&](const clang::Stmt *absl_nonnull s) {
    if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(s)) {
      std::string name = NameOfField(FieldOf(member));
      return name == kNoReply || (name == kProcessing && AsksForSent());
    }
    const auto *call = llvm::dyn_cast<CallExpr>(s);
    if (call == nullptr) {
      return false;
    }
    std::optional<BitOp> op = FlagOp(call, Context());
    bool of_bit =
        op.has_value() &&
        (assumed_.bits.contains(op->bit) ||
         (event_ == Event::kHandsOn && layout_.bits.contains(op->bit)));
    return of_bit || IsEvent(call) ||
           (event_ == Event::kHandsOn && GivesZeroed(call));
  });
}

bool FlagRunner::Matters(const FuseFunction &f) {
  auto [it, first] = matters_.try_emplace(&f, false);
  if (first) {
    it->second = absl::c_any_of(program_.LedToBy(f),
                                [&](const FuseFunction *absl_nonnull one) {
                                  return MattersAlone(*one);
                                });
  }
  return it->second;
}

Val FlagRunner::Load(State &s, const Val &address,
                     const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kStatic) {
    return LoadStatic(address);
  }
  if (address.kind == Kind::kPointer && s.IsLocal(address.base)) {
    return s.Held({address.base, address.n}, WidthOf(lvalue, Context()))
        .value_or(s.New());
  }
  std::string name = NameOfLvalue(lvalue);
  if (assumed_.noreply.has_value() && name == kNoReply) {
    return Val::Int(*assumed_.noreply ? 1 : 0);
  }
  if (name == kProcessing) {
    return s.New({.field = std::string(kList)});
  }
  if (name == "list_head.next" &&
      (address.kind == Kind::kPointer || address.kind == Kind::kWithin) &&
      absl::c_linear_search(std::array{kList, kInList},
                            s.bases.at(address.base).field)) {
    Val next = s.New({.field = std::string(kInList)});
    next.n = layout_.list;
    return next;
  }
  return s.New();
}

void FlagRunner::Store(State &s, const Val &address, Val v,
                       const Expr *absl_nonnull lvalue) {
  if (NameOfLvalue(lvalue) == kNoReply) {
    Refuse("it changes noreply");
  }
  bool known = address.kind == Kind::kPointer || address.kind == Kind::kWithin;
  if (!known || !s.IsLocal(address.base)) {
    return;
  }
  if (address.kind == Kind::kWithin) {
    s.Lose(address.base);
    return;
  }
  s.Put({address.base, address.n}, WidthOf(lvalue, Context()),
        v.kind == Kind::kAny ? s.New() : v);
}

Val FlagRunner::BitOf(State &s, const Val &request, const std::string &bit,
                      int64_t number) const {
  if (request.kind == Kind::kPointer) {
    int64_t place = PlaceOfBit(request.n + layout_.flags, number);
    if (std::optional<Val> held = s.Held({request.base, place}, 1)) {
      return *held;
    }
    if (bit == kSent && s.bases.at(request.base).field == kInList) {
      return Val::Int(1);
    }
  }
  auto assumed = assumed_.bits.find(bit);
  return assumed == assumed_.bits.end() ? s.New()
                                        : Val::Int(assumed->second ? 1 : 0);
}

Val FlagRunner::Change(State &s, const BitOp &op, const Val &flags) {
  Val request = flags;
  request.n -= layout_.flags;
  Val was = op.asks ? BitOf(s, request, op.bit, op.number) : Val{};
  if (op.to.has_value() && request.kind == Kind::kPointer) {
    s.Put({request.base, PlaceOfBit(flags.n, op.number)}, 1,
          Val::Int(*op.to ? 1 : 0));
  }
  return was;
}

void FlagRunner::HandOn(State &s, const Val &request) {
  if (request.kind == Kind::kInt) {
    // There was no memory for it, where the kernel asks for some without fail
    // (__GFP_NOFAIL): it has used the pointer by now, so no path comes here.
    return;
  }
  auto known = [&](std::string_view bit) {
    std::string name(bit);
    return s.Truth(BitOf(s, request, name, layout_.bits.at(name)));
  };
  found_.handed.push_back(
      {.reply = known(kIsReply), .interrupted = known(kInterrupted)});
}

bool FlagRunner::HasSent(State &s, const CallExpr *absl_nonnull e,
                         const std::vector<Val> &given) const {
  std::string sent(kSent);
  for (unsigned i = 0; i < e->getNumArgs(); ++i) {
    Val request = given[i];
    if (event_ == Event::kInterrupts && i == 0) {
      request.n -= layout_.interrupts;
    } else if (!IsRecord(e->getArg(i)->getType(), "fuse_req")) {
      continue;
    }
    return s.Truth(BitOf(s, request, sent, layout_.bits.at(sent))) == true;
  }
  return false;
}

// What a function that is not followed returns, given `given`.
Val FlagRunner::Returned(State &s, const CallExpr *absl_nonnull e,
                         const std::vector<Val> &given) {
  if (GivesZeroed(e)) {
    return s.New({.zeroed = true, .allocated = true});
  }
  const FunctionDecl *callee = e->getDirectCallee();
  std::string_view name = callee == nullptr ? "" : NameOf(callee);
  if (name == "__builtin_expect") {
    return given[0];
  }
  if (name == "ERR_PTR" && given[0].kind == Kind::kInt && given[0].n != 0) {
    return {.kind = Kind::kError};
  }
  if (name == "IS_ERR" && given[0].kind == Kind::kError) {
    return Val::Int(1);
  }
  if (name == "IS_ERR" && given[0].kind == Kind::kPointer &&
      s.bases.at(given[0].base).allocated) {
    return Val::Int(0);
  }
  s.Give(given);
  return s.New();
}

FlagRunner::Outcomes FlagRunner::Call(State s, const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  if (IsEvent(e)) {
    found_.happened = true;
    found_.unsent = found_.unsent || !HasSent(s, e, given);
    if (event_ == Event::kHandsOn) {
      bool by_list = e->getDirectCallee() != nullptr;
      Val request = by_list ? given[0] : given[1];
      request.n -= by_list ? layout_.list : 0;
      HandOn(s, request);
    }
    // The path need go on no further.
    return {};
  }
  std::optional<BitOp> op = FlagOp(e, Context());
  const FuseFunction *ours = program_.Ours(e->getDirectCallee());
  if (ours != nullptr && Matters(*ours)) {
    return Run(ours->decl, given, std::move(s));
  }
  Val returned =
      op.has_value() ? Change(s, *op, given[1]) : Returned(s, e, given);
  Outcomes out;
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

bool FlagRunner::Follow(const FuseFunction &f) {
  State s;
  std::vector<Val> arguments;
  arguments.reserve(f.decl->getNumParams());
  for (unsigned i = 0; i < f.decl->getNumParams(); ++i) {
    arguments.push_back(s.New());
  }
  Run(f.decl, arguments, std::move(s));
  return why_.empty();
}

// ---- Who has a request in a variable of its own ----

// `f`, which has a request in `var`.
struct Holder {
  const FuseFunction *absl_nonnull f;
  const VarDecl *absl_nonnull var;
};

// The variable `x` of a request in `x->FIELD`, or `&x->FIELD`; null for any
// other.
const VarDecl *absl_nullable RequestOf(const Expr *absl_nonnull e) {
  e = e->IgnoreParenCasts();
  if (const Expr *addressed = AddressedBy(e)) {
    e = addressed;
  }
  const clang::MemberExpr *member = MemberOf(e);
  return member == nullptr ? nullptr : NamedVariable(member->getBase());
}

int64_t TimesNamed(const FuseProgram &program,
                   const std::vector<const clang::Stmt *> &stmts,
                   const FuseFunction &f) {
  return absl::c_count_if(stmts, [&](const clang::Stmt *absl_nonnull s) {
    const auto *named = llvm::dyn_cast<clang::DeclRefExpr>(s);
    return named != nullptr &&
           program.Ours(llvm::dyn_cast<FunctionDecl>(named->getDecl())) == &f;
  });
}

// Whether `f` is called by its name alone, but for a struct's field `but`.
bool IsOnlyCalled(const FuseProgram &program, const FuseFunction &f,
                  std::string_view but) {
  for (const auto &one : program.functions()) {
    int64_t calls =
        absl::c_count_if(one->stmts, [&](const clang::Stmt *absl_nonnull s) {
          return program.Ours(CalleeOf(s)) == &f;
        });
    if (calls != TimesNamed(program, one->stmts, f)) {
      return false;
    }
  }
  return absl::c_all_of(
      program.variables(), [&](const VarDecl *absl_nonnull var) {
        if (!var->hasInit()) {
          return true;
        }
        Statements all;
        all.TraverseStmt(const_cast<Expr *>(var->getInit()));
        int64_t named = TimesNamed(program, all.all, f);
        const auto *list = llvm::dyn_cast<clang::InitListExpr>(var->getInit());
        if (named == 0 || list == nullptr) {
          return named == 0;
        }
        absl::btree_map<std::string, const Expr *> fields = FieldsOf(list);
        auto field = fields.find(std::string(but));
        if (field == fields.end()) {
          return false;
        }
        Statements in;
        in.TraverseStmt(const_cast<Expr *>(field->second));
        return TimesNamed(program, in.all, f) == named;
      });
}

// The functions that have the request of one of `holders` in a variable that is
// no parameter, up from who calls it.
struct Owners {
  FunctionSet functions = {};
  std::string why = {};  // they are not known
};

// Adds to `holders` who gives `f` its parameter `index`, a request.
void AddGivers(const FuseProgram &program, const FuseFunction &f,
               unsigned index, std::vector<Holder> &holders, Owners &owners) {
  for (const auto &caller : program.functions()) {
    for (const clang::Stmt *s : caller->stmts) {
      if (program.Ours(CalleeOf(s)) != &f) {
        continue;
      }
      const VarDecl *var =
          NamedVariable(llvm::cast<CallExpr>(s)->getArg(index));
      if (var != nullptr) {
        holders.push_back({.f = caller.get(), .var = var});
      } else {
        owners.why = absl::StrCat(caller->where, " gives ", f.where,
                                  " a request that is in no variable");
      }
    }
  }
}

Owners OwnersOf(const FuseProgram &program, std::vector<Holder> holders) {
  Owners owners;
  absl::flat_hash_set<const VarDecl *> seen;
  while (!holders.empty()) {
    Holder one = holders.back();
    holders.pop_back();
    if (!seen.insert(one.var).second) {
      continue;
    }
    const auto *parameter = llvm::dyn_cast<clang::ParmVarDecl>(one.var);
    if (parameter == nullptr) {
      owners.functions.insert(one.f);
      continue;
    }
    if (!IsOnlyCalled(program, *one.f, "")) {
      owners.why = absl::StrCat(one.f->where, " is not only called by name");
    }
    AddGivers(program, *one.f, parameter->getFunctionScopeIndex(), holders,
              owners);
  }
  return owners;
}

// ---- The kernel ----

class Answers {
 public:
  Answers(std::string_view kernel, const FuseProgram &program)
      : kernel_(kernel), program_(program) {}

  std::vector<std::string> With(std::vector<std::string> rows);

 private:
  // What one that sends does, with noreply not set and set.
  struct Opened {
    std::vector<Handed> handed = {};
    bool waits = false;  // it waits, and may be interrupted
  };
  struct Answer {
    bool yes = false;
    bool no = false;
    bool interrupt = false;

    void Add(const Answer &other) {
      yes |= other.yes;
      no |= other.no;
      interrupt |= other.interrupt;
    }
  };

  void Read();
  void ReadOp(const FuseFunction &f, const BitOp &op,
              const Expr *absl_nonnull flags);
  void ReadFlags(const FuseFunction &f);
  // Notes in `holders` that `f` has a request in the variable that `e` is a
  // field of; a row, that it does `what` to one, where that is in none.
  void Hold(const FuseFunction &f, const Expr *absl_nonnull e,
            std::string_view what, std::vector<Holder> &holders);
  // Who has one of `holders` in a variable of its own; a row for each that is
  // none of `made`, who makes one.
  FunctionSet OwnersIn(const std::vector<Holder> &holders,
                       const FunctionSet &made, std::string_view what);
  void Open();
  void Await();
  void CheckSender(const FuseFunction &f);
  // Whether `f` comes to `event` for a request that no daemon was given.
  bool Unsent(const FuseFunction &f, Event event);
  void CheckAsker(const FuseFunction &f);
  // Whether `f` itself asks for an interrupt.
  bool Asks(const FuseFunction &f) const;
  void Interrupt();
  // Runs `f`, with a row where it is not followed.
  std::optional<Found> Follow(const FuseFunction &f, Event event,
                              Assumed assumed);
  void NotDerived(std::string_view where, std::string_view why) {
    all_known_ = false;
    rows_.push_back(
        absl::StrCat(kernel_, " ", where,
                     " not derived: whether a request is answered: ", why));
  }
  Answer OfFunction(const FuseFunction &f, bool noreply) const;
  Answer Of(std::string_view via, bool noreply) const;
  std::string Text(std::string_view row) const;

  std::string kernel_;
  const FuseProgram &program_;
  Layout layout_;
  bool all_known_ = true;
  std::vector<Holder> made_;     // a request has what it sends
  std::vector<Holder> replied_;  // FR_ISREPLY is changed
  std::vector<Holder> waiting_;  // FR_INTERRUPTED is set
  FunctionSet awaiting_;         // it is a request that a daemon was given
  FunctionSet senders_;          // of what is interrupted
  absl::flat_hash_map<std::pair<const FuseFunction *, bool>, Opened> openers_;
  // Whether some request with an answer, and one without, is awaited.
  absl::flat_hash_map<bool, bool> awaited_;
  std::vector<std::string> rows_;
};

void Answers::Hold(const FuseFunction &f, const Expr *absl_nonnull e,
                   std::string_view what, std::vector<Holder> &holders) {
  const VarDecl *var = RequestOf(e);
  if (var == nullptr) {
    NotDerived(f.where,
               absl::StrCat("it ", what, " one that is in no variable"));
    return;
  }
  holders.push_back({.f = &f, .var = var});
}

// Notes what `f` does by `op` to the flags at `flags`.
void Answers::ReadOp(const FuseFunction &f, const BitOp &op,
                     const Expr *absl_nonnull flags) {
  if (op.bit != kIsReply && op.bit != kSent && op.bit != kInterrupted) {
    return;
  }
  layout_.bits[op.bit] = op.number;
  if (op.bit == kIsReply && op.to.has_value()) {
    Hold(f, flags, kReplies, replied_);
  }
  if (op.to != true) {
    return;
  }
  if (op.bit == kSent) {
    awaiting_.insert(&f);
  } else if (op.bit == kInterrupted) {
    Hold(f, flags, kInterrupts, waiting_);
  }
}

void Answers::ReadFlags(const FuseFunction &f) {
  Statements followed;
  for (const clang::Stmt *s : f.stmts) {
    const auto *call = llvm::dyn_cast<CallExpr>(s);
    std::optional<BitOp> op =
        call == nullptr ? std::nullopt : FlagOp(call, f.decl->getASTContext());
    if (op.has_value()) {
      ReadOp(f, *op, call->getArg(1));
    }
    if (const Expr *part = op.has_value() ? call->getArg(1) : HarmlessPart(s)) {
      followed.TraverseStmt(const_cast<Expr *>(part));
    }
  }
  for (const clang::Stmt *s : f.stmts) {
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
    if (member == nullptr || NameOfField(FieldOf(member)) != kFlags) {
      continue;
    }
    layout_.Place(FieldOf(member));
    if (!absl::c_linear_search(followed.all, member)) {
      NotDerived(f.where, "it uses the flags as is not followed");
      return;
    }
  }
}

void Answers::Read() {
  for (const auto &f : program_.functions()) {
    ReadFlags(*f);
    for (const clang::Stmt *s : f->stmts) {
      const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
      if (assign != nullptr && assign->isAssignmentOp() &&
          NameOfLvalue(assign->getLHS()) == "fuse_req.args") {
        Hold(*f, assign->getLHS(), "gives arguments to", made_);
      }
      const auto *call = llvm::dyn_cast<CallExpr>(s);
      if (call != nullptr && PutsWithGiven(call)) {
        awaiting_.insert(f.get());
      }
      if (call != nullptr && PutsInList(call, "fuse_req.intr_entry")) {
        senders_.insert(f.get());
      }
    }
  }
}

std::optional<Found> Answers::Follow(const FuseFunction &f, Event event,
                                     Assumed assumed) {
  FlagRunner runner(program_, layout_, senders_, event, std::move(assumed));
  if (!runner.Follow(f)) {
    NotDerived(f.where, runner.why());
    return std::nullopt;
  }
  return runner.found();
}

FunctionSet Answers::OwnersIn(const std::vector<Holder> &holders,
                              const FunctionSet &made, std::string_view what) {
  Owners owners = OwnersOf(program_, holders);
  if (!owners.why.empty()) {
    NotDerived("fs/fuse", owners.why);
  }
  for (const FuseFunction *f : owners.functions) {
    if (!made.contains(f)) {
      NotDerived(f->where,
                 absl::StrCat("it ", what, " one that it did not make"));
    }
  }
  return std::move(owners.functions);
}

void Answers::Open() {
  Owners openers = OwnersOf(program_, made_);
  if (!openers.why.empty()) {
    NotDerived("fs/fuse", openers.why);
  }
  OwnersIn(replied_, openers.functions, kReplies);
  FunctionSet waiters = OwnersIn(waiting_, openers.functions, kInterrupts);
  for (const FuseFunction *f : openers.functions) {
    for (bool noreply : {false, true}) {
      Opened &opened = openers_[{f, noreply}];
      opened.waits = waiters.contains(f);
      if (std::optional<Found> ran =
              Follow(*f, Event::kHandsOn, {.noreply = noreply})) {
        opened.handed = ran->handed;
      }
    }
  }
}

void Answers::Await() {
  for (const FuseFunction *f : awaiting_) {
    std::vector<std::string_view> which;
    bool followed = true;
    for (bool reply : {true, false}) {
      std::optional<Found> ran = Follow(
          *f, Event::kAwaits, {.bits = {{std::string(kIsReply), reply}}});
      followed = followed && ran.has_value();
      if (!ran.has_value() || ran->happened) {
        awaited_[reply] = true;
        which.emplace_back(reply ? "yes" : "no");
      }
    }
    if (followed) {
      rows_.push_back(absl::StrCat(kernel_, " awaits ", f->where,
                                   " | reply=", absl::StrJoin(which, ",")));
    }
  }
}

bool Answers::Unsent(const FuseFunction &f, Event event) {
  std::optional<Found> ran =
      Follow(f, event, {.bits = {{std::string(kSent), false}}});
  return ran.has_value() && ran->unsent;
}

// The functions that call `f`.
std::vector<const FuseFunction *> CallersOf(const FuseProgram &program,
                                            const FuseFunction &f) {
  std::vector<const FuseFunction *> callers;
  for (const auto &one : program.functions()) {
    if (absl::c_any_of(one->stmts, [&](const clang::Stmt *absl_nonnull s) {
          return program.Ours(CalleeOf(s)) == &f;
        })) {
      callers.push_back(one.get());
    }
  }
  return callers;
}

// `f` puts what is interrupted where the daemon reads it: only for a request
// that was given to a daemon. It asks that itself, or each that asks for an
// interrupt does, or each that calls one of those.
void Answers::CheckSender(const FuseFunction &f) {
  if (!IsOnlyCalled(program_, f, "send_interrupt")) {
    NotDerived(f.where, "it is not only called, or by send_interrupt");
  }
  if (!Unsent(f, Event::kInterrupts)) {
    return;
  }
  std::vector<const FuseFunction *> work;
  for (const auto &one : program_.functions()) {
    if (Asks(*one)) {
      work.push_back(one.get());
    }
  }
  FunctionSet seen(work.begin(), work.end());
  while (!work.empty()) {
    const FuseFunction *one = work.back();
    work.pop_back();
    if (!Unsent(*one, Event::kAsks)) {
      continue;
    }
    std::vector<const FuseFunction *> callers = CallersOf(program_, *one);
    if (callers.empty() || !IsOnlyCalled(program_, *one, "")) {
      NotDerived(one->where, "it interrupts what no daemon was given");
    }
    absl::c_copy_if(callers, std::back_inserter(work),
                    [&](const FuseFunction *absl_nonnull caller) {
                      return seen.insert(caller).second;
                    });
  }
}

bool Answers::Asks(const FuseFunction &f) const {
  return absl::c_any_of(f.stmts, [&](const clang::Stmt *absl_nonnull s) {
    const auto *call = llvm::dyn_cast<CallExpr>(s);
    return call != nullptr &&
           (IsBy(call, kSendInterrupt) ||
            senders_.contains(program_.Ours(call->getDirectCallee())));
  });
}

// `f`, if it asks for an interrupt, does so only for a request whose sender was
// interrupted.
void Answers::CheckAsker(const FuseFunction &f) {
  if (!Asks(f)) {
    return;
  }
  std::optional<Found> ran =
      Follow(f, Event::kAsks, {.bits = {{std::string(kInterrupted), false}}});
  if (ran.has_value() && ran->happened) {
    NotDerived(f.where, "it interrupts one whose sender was not");
  }
}

void Answers::Interrupt() {
  if (senders_.empty()) {
    NotDerived("fs/fuse", "nothing is found that sends an INTERRUPT");
  }
  for (const FuseFunction *f : senders_) {
    CheckSender(*f);
  }
  for (const auto &f : program_.functions()) {
    CheckAsker(*f);
  }
  if (!all_known_) {
    return;
  }
  absl::btree_set<std::string> waiting;
  for (const Holder &one : waiting_) {
    waiting.insert(one.f->where);
  }
  for (const FuseFunction *f : senders_) {
    rows_.push_back(absl::StrCat(kernel_, " interrupts ", f->where,
                                 " | awaited | waited for in ",
                                 absl::StrJoin(waiting, ", ")));
  }
}

// What a send does that `f`, or what `f` leads to, hands on.
Answers::Answer Answers::OfFunction(const FuseFunction &f, bool noreply) const {
  Answer answer;
  for (const FuseFunction *led : program_.LedToBy(f)) {
    auto opened = openers_.find({led, noreply});
    if (opened == openers_.end()) {
      continue;
    }
    for (const Handed &handed : opened->second.handed) {
      answer.Add({.yes = handed.reply.value_or(true),
                  .no = !handed.reply.value_or(false),
                  .interrupt = opened->second.waits ||
                               handed.interrupted.value_or(true)});
    }
  }
  return answer;
}

// What a send does by a function that is called `via`.
Answers::Answer Answers::Of(std::string_view via, bool noreply) const {
  Answer answer;
  if (!all_known_) {
    return {.yes = true, .no = true, .interrupt = true};
  }
  for (const auto &f : program_.functions()) {
    if (NameOf(f->decl) == via) {
      answer.Add(OfFunction(*f, noreply));
    }
  }
  if (!answer.yes && !answer.no) {
    return {.yes = true, .no = true, .interrupt = true};  // no send is found
  }
  bool awaited = (answer.yes && awaited_.contains(true)) ||
                 (answer.no && awaited_.contains(false));
  answer.interrupt &= awaited;
  return answer;
}

// The fields of `row`, a derived one.
std::string Answers::Text(std::string_view row) const {
  std::vector<std::string_view> fields = absl::StrSplit(row, " | ");
  auto field = [&](std::string_view name) {
    auto it = absl::c_find_if(
        fields, [&](std::string_view one) { return one.starts_with(name); });
    return it == fields.end() ? std::string_view() : it->substr(name.size());
  };
  // One that is written by hand is no request, so nobody waits for it.
  Answer answer = {.no = true};
  if (field("header=").empty()) {
    // Neither is said of an object that may not be filled (`flags=any`).
    answer = {};
    for (bool noreply : {false, true}) {
      if (!absl::StrContains(field("flags="),
                             noreply ? "noreply:0" : "noreply:1")) {
        answer.Add(Of(field("via="), noreply));
      }
    }
  }
  std::string_view reply = "may";
  if (answer.yes != answer.no) {
    reply = answer.yes ? "yes" : "no";
  }
  return absl::StrCat(" | reply=", reply,
                      " | interrupt=", answer.interrupt ? "may" : "no");
}

std::vector<std::string> Answers::With(std::vector<std::string> rows) {
  Read();
  bool known = absl::c_all_of(
      std::array{kIsReply, kSent, kInterrupted},
      [&](std::string_view bit) { return layout_.bits.contains(bit); });
  if (!known || awaiting_.empty()) {
    NotDerived("fs/fuse", "its flags are not as they were known");
  } else {
    Open();
    Await();
    Interrupt();
  }
  for (std::string &row : rows) {
    size_t guard = row.find(" | guard=");
    if (absl::StrContains(row, " derived | ") && guard != std::string::npos) {
      row.insert(guard, Text(row));
    }
  }
  absl::c_move(rows_, std::back_inserter(rows));
  return rows;
}

}  // namespace

std::vector<std::string> WithAnswers(std::string_view kernel,
                                     std::span<clang::ASTContext *const> units,
                                     std::string_view root,
                                     std::vector<std::string> rows) {
  FuseProgram program(units, root);
  return Answers(kernel, program).With(std::move(rows));
}

}  // namespace dcfs
