// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/waited_sends.h"

#include <array>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/counted_code.h"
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
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

// As in references.h: one that no kernel comes near.
constexpr int kMaxSteps = 100'000;
constexpr std::string_view kWaits = "__fuse_request_send";
constexpr std::string_view kSends = "fuse_send_one";
constexpr std::string_view kAborts = "fuse_args.abort_on_kill";
// -ERESTARTSYS (include/linux/errno.h), as one of the errors of a wait.
constexpr int64_t kSignal = -512;
// Where in a request no field is: what its arguments' abort_on_kill is.
constexpr int64_t kAbortsAt = -1;

// What it waits by, and what takes a request from its list.
constexpr auto kFollowed = std::to_array<std::string_view>(
    {"request_wait_answer", "fuse_remove_pending_req",
     "fuse_uring_remove_pending_req"});

// What is known of a request (PathBase::field).
constexpr std::string_view kPending = "is on its list";
constexpr std::string_view kOver = "is over";

// The name of the constant that `e` is; empty when it is none.
std::string_view ConstantNamed(const Expr *absl_nonnull e) {
  const auto *ref =
      llvm::dyn_cast<clang::DeclRefExpr>(e->IgnoreParenImpCasts());
  return ref != nullptr && llvm::isa<clang::EnumConstantDecl>(ref->getDecl())
             ? std::string_view(ref->getDecl()->getName())
             : "";
}

// Follows a request through who sends it. Each path ends where
//   FR_FINISHED was seen to be set; or
//   the request was taken from its list while FR_PENDING was set, as where a
//   signal ends the wait; or
//   its arguments have abort_on_kill: Linux 7.1 and 7.2 then abort the
//   connection and do not wait. NotWaitedFor asks who sets that.
class WaitRunner : private PathRunner {
 public:
  explicit WaitRunner(const FuseProgram &fuse)
      : PathRunner(kMaxSteps, /*counts=*/false), fuse_(fuse) {}

  // Why `f`, whose parameter is the request, may end before it is over; empty
  // where it does not.
  std::string WhyNot(const FunctionDecl &f) {
    const clang::RecordDecl *request = RecordOf(f.getParamDecl(0)->getType());
    const clang::FieldDecl *flags = FieldNamed(request, "flags");
    const clang::FieldDecl *list = FieldNamed(request, "list");
    if (flags == nullptr || list == nullptr) {
      return "a request has no flags, or no list";
    }
    flags_ = OffsetOf(flags);
    list_ = OffsetOf(list);
    State s;
    Val given = s.New({.nonzero = true});
    // As who calls it has the request, it is known to the end.
    s.frames.push_back({.returned = given});
    for (const Outcome &one : Run(&f, {given}, std::move(s))) {
      std::optional<Val> aborts =
          one.state.Held({RequestOf(one.state), kAbortsAt}, 1);
      if (Known(one.state) != kOver &&
          (!aborts.has_value() || one.state.Truth(*aborts) != true)) {
        Refuse("it may end before the request it sent did");
      }
    }
    return why_;
  }

 private:
  static int RequestOf(const State &s) {
    return s.frames.front().returned.base;
  }
  static std::string_view Known(const State &s) {
    return s.bases.at(RequestOf(s)).field;
  }
  static void Know(State &s, std::string_view what) {
    s.bases.at(RequestOf(s)).field = std::string(what);
  }
  // Whether `v` is the address of what is `at` bytes into the request.
  static bool IsAt(const State &s, const Val &v, int64_t at) {
    return v.kind == Kind::kPointer && v.base == RequestOf(s) && v.n == at;
  }

  void Refuse(std::string_view why) override {
    if (why_.empty()) {
      why_ = std::string(why);
    }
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
  static Outcomes TestBit(State s, std::string_view flag);
  // What is not followed may let a lock go, and then the request may be taken
  // from its list by who reads it.
  static void Other(State &s, const std::vector<Val> &given) {
    s.Give(given);
    if (Known(s) == kPending) {
      Know(s, "");
    }
  }
  void Assembly(State &s, const std::vector<Val> &given) override {
    Other(s, given);
  }
  void Cleanup(State & /*s*/, const clang::VarDecl & /*var*/) override {}

  const FuseProgram &fuse_;
  int64_t flags_ = 0;  // where these are in a request
  int64_t list_ = 0;
  std::string why_;
};

Val WaitRunner::Load(State &s, const Val &address,
                     const Expr *absl_nonnull lvalue) {
  if (address.kind == Kind::kStatic) {
    return LoadStatic(address);
  }
  if (address.kind == Kind::kPointer && s.IsLocal(address.base)) {
    return s.Held({address.base, address.n}, WidthOf(lvalue, Context()))
        .value_or(s.New());
  }
  Val v = s.New();
  if (NameOfLvalue(lvalue) == kAborts) {
    s.Put({RequestOf(s), kAbortsAt}, 1, v);
  }
  return v;
}

void WaitRunner::Store(State &s, const Val &address, Val v,
                       const Expr *absl_nonnull lvalue) {
  if (address.base < 0 || !s.IsLocal(address.base)) {
    return;
  }
  if (address.kind == Kind::kWithin) {
    s.Lose(address.base);
  } else {
    s.Put({address.base, address.n}, WidthOf(lvalue, Context()), v);
  }
}

// `flag` of the request is asked for.
WaitRunner::Outcomes WaitRunner::TestBit(State s, std::string_view flag) {
  State set = s;
  if (flag == "FR_FINISHED") {
    Know(set, kOver);
  } else if (flag == "FR_PENDING" && Known(s) != kOver) {
    Know(set, kPending);
  }
  Outcomes out;
  out.push_back({.state = std::move(set), .returned = Val::NonZero()});
  out.push_back({.state = std::move(s), .returned = Val::Int(0)});
  return out;
}

WaitRunner::Outcomes WaitRunner::Call(State s, const CallExpr *absl_nonnull e) {
  std::vector<Val> given;
  absl::c_transform(e->arguments(), std::back_inserter(given),
                    [&](const Expr *absl_nonnull one) { return s.Get(one); });
  const FunctionDecl *callee = e->getDirectCallee();
  std::string_view name = callee == nullptr ? "" : NameOf(callee);
  if (absl::EndsWith(name, "test_bit") && IsAt(s, given[1], flags_)) {
    return TestBit(std::move(s), ConstantNamed(e->getArg(0)));
  }
  const FuseFunction *ours = fuse_.Ours(callee);
  if (ours != nullptr && absl::c_linear_search(kFollowed, name)) {
    return Run(ours->decl, given, std::move(s));
  }
  if (name == "list_del" && IsAt(s, given[0], list_) && Known(s) == kPending) {
    Know(s, kOver);
  }
  Outcomes out;
  Val returned;
  if (name == "__builtin_expect") {
    returned = given[0];
  } else if (name == "__builtin_constant_p") {
    returned =
        Val::Int(ConstantOf(e->getArg(0), Context()).has_value() ? 1 : 0);
  } else if (name == "prepare_to_wait_event") {
    Other(s, given);
    out.push_back({.state = s, .returned = Val::Int(kSignal)});
    returned = Val::Int(0);
  } else {
    Other(s, given);
    returned = s.New();
  }
  out.push_back({.state = std::move(s), .returned = returned});
  return out;
}

bool Calls(const FuseFunction &f, std::string_view name) {
  return absl::c_any_of(f.stmts, [&](const clang::Stmt *absl_nonnull s) {
    const FunctionDecl *callee = CalleeOf(s);
    return callee != nullptr && NameOf(callee) == name;
  });
}

// Whether `s` may have arguments of a request say that it is not waited for.
bool SaysAbort(const clang::Stmt *absl_nonnull s) {
  if (const auto *list = llvm::dyn_cast<clang::InitListExpr>(s)) {
    if (!list->isSemanticForm() || !IsRecord(list->getType(), "fuse_args")) {
      return false;
    }
    auto fields = FieldsOf(list);
    auto it = fields.find("abort_on_kill");
    return it != fields.end() &&
           !llvm::isa_and_nonnull<clang::ImplicitValueInitExpr>(it->second);
  }
  const auto *e = llvm::dyn_cast<clang::BinaryOperator>(s);
  return e != nullptr && e->isAssignmentOp() &&
         NameOfLvalue(e->getLHS()) == kAborts;
}

bool ReadsHandle(const FuseFunction *absl_nonnull f) {
  return absl::c_any_of(f->stmts, [](const clang::Stmt *absl_nonnull s) {
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
    return member != nullptr && NameOfField(FieldOf(member)) == kHandle;
  });
}

// Whether `f` is given a request, or the arguments of one.
bool IsGivenRequest(const FuseFunction &f) {
  return absl::c_any_of(f.decl->parameters(),
                        [](const clang::ParmVarDecl *absl_nonnull one) {
                          return IsRecord(one->getType(), "fuse_req") ||
                                 IsRecord(one->getType(), "fuse_args");
                        });
}

// Whether `f`, which is given a request, puts it in a list, as one that is sent
// later.
bool QueuesIt(const FuseFunction &f) {
  return absl::c_any_of(f.stmts, [](const clang::Stmt *absl_nonnull s) {
    const FunctionDecl *callee = CalleeOf(s);
    const Expr *entry =
        callee != nullptr && absl::StartsWith(NameOf(callee), "list_add")
            ? AddressedBy(llvm::cast<CallExpr>(s)->getArg(0))
            : nullptr;
    return entry != nullptr && NameOfLvalue(entry) == "fuse_req.list";
  });
}

// Why `f` may send a request that it is given and go on; empty where it waits.
std::vector<std::string> SentBeside(const FuseProgram &fuse,
                                    const FuseFunction &f) {
  std::vector<std::string> refused;
  bool waits = false;
  for (const FuseFunction *led : fuse.LedToBy(f)) {
    if (NameOf(led->decl) == kWaits) {
      waits = true;
    } else if (IsGivenRequest(*led) &&
               (Calls(*led, kSends) || QueuesIt(*led))) {
      refused.push_back(
          absl::StrCat(led->where,
                       ": it sends a request that fuse_simple_request is "
                       "given, and does not wait"));
    }
  }
  if (!waits) {
    refused.push_back(
        absl::StrCat(f.where, ": it does not wait for what it sends"));
  }
  return refused;
}

// The functions of `fuse` that a request's `end` is set to. One is given a
// request that is over, and may send others, as a RELEASE. That it does not
// send the same again is what the `end` rows say.
absl::flat_hash_set<const FunctionDecl *> SetAsEnd(const FuseProgram &fuse) {
  absl::flat_hash_set<const FunctionDecl *> found;
  for (const auto &f : fuse.functions()) {
    for (const clang::Stmt *s : f->stmts) {
      const auto *store = llvm::dyn_cast<clang::BinaryOperator>(s);
      const auto *to = store != nullptr && store->isAssignmentOp() &&
                               NameOfLvalue(store->getLHS()) == kEndField
                           ? llvm::dyn_cast<clang::DeclRefExpr>(
                                 store->getRHS()->IgnoreParenImpCasts())
                           : nullptr;
      const FuseFunction *end =
          to == nullptr
              ? nullptr
              : fuse.Ours(llvm::dyn_cast<FunctionDecl>(to->getDecl()));
      if (end != nullptr) {
        found.insert(end->decl);
      }
    }
  }
  return found;
}

}  // namespace

absl::flat_hash_set<const FunctionDecl *> SendsUnwaited(
    const FuseProgram &fuse) {
  absl::flat_hash_set<const FunctionDecl *> ends = SetAsEnd(fuse);
  absl::flat_hash_set<const FunctionDecl *> found;
  for (const auto &f : fuse.functions()) {
    bool sends = absl::c_any_of(
        fuse.LedToBy(*f), [](const FuseFunction *absl_nonnull led) {
          return NameOf(led->decl) == kSends || Calls(*led, kSends);
        });
    if (sends && IsGivenRequest(*f) && !ends.contains(f->decl) &&
        !SentBeside(fuse, *f).empty()) {
      found.insert(f->decl);
    }
  }
  return found;
}

absl::btree_set<std::string> NotWaitedFor(const FuseProgram &fuse) {
  absl::btree_set<std::string> refused;
  if (absl::c_none_of(fuse.functions(),
                      [](const auto &f) { return ReadsHandle(f.get()); })) {
    return refused;
  }
  absl::btree_set<std::string_view> missing = {kWaits, kSendsAndWaits};
  for (const auto &f : fuse.functions()) {
    std::string_view name = NameOf(f->decl);
    missing.erase(name);
    if (name == kWaits) {
      if (std::string why = WaitRunner(fuse).WhyNot(*f->decl); !why.empty()) {
        refused.insert(absl::StrCat(f->where, ": ", why));
      }
    } else if (name == kSendsAndWaits) {
      absl::c_copy(SentBeside(fuse, *f), std::inserter(refused, refused.end()));
    }
    if (absl::c_any_of(f->stmts, SaysAbort) &&
        (IsGivenRequest(*f) || absl::c_any_of(fuse.LedToBy(*f), ReadsHandle))) {
      refused.insert(absl::StrCat(
          f->where,
          ": it has a request that is not waited for, which may have a "
          "handle"));
    }
  }
  for (std::string_view name : missing) {
    refused.insert(absl::StrCat(name, " is not read"));
  }
  return refused;
}

}  // namespace dcfs
