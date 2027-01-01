// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/outside_waits.h"

#include <array>
#include <cstddef>
#include <iterator>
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
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/lock_runner.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::CallExpr;
using clang::FunctionDecl;
using clang::Stmt;
using Names = absl::btree_set<std::string>;

// What sleeps until somebody wakes it, by what it is called. No name that is
// missing here is passed over: what is not read has a row that says so.
constexpr auto kSleeps = std::to_array<std::string_view>({
    "io_schedule",
    "schedule",
    "schedule_timeout",
    "wait_for_completion",
});
// The same of a folio, for its lock or for the end of its writeback.
constexpr std::string_view kFolioWait = "folio_wait_";

// What a wait is for: a lock, or to be woken in a function.
constexpr std::string_view kFor = "for ";
constexpr std::string_view kIn = "in ";

// What a call is of that names neither a function nor a pointer.
constexpr std::string_view kNotKnown = "what is not known";

// The instructions of each architecture that go on elsewhere, and may come
// back: x86-64, arm64 and MIPS.
constexpr auto kGoesTo = std::to_array<std::string_view>(
    {"b", "bl", "blr", "br", "call", "j", "jal", "jalr", "jmp", "jr"});
// The section that says where an address may have no page: the kernel then runs
// what handles that.
constexpr std::string_view kFaults = "__ex_table";
// What only a BUG or a WARN has: its section, and the instructions of MIPS.
constexpr auto kOfBug =
    std::to_array<std::string_view>({"__bug_table", "break", "tne"});

// What one function does itself.
struct Itself {
  Names waits = {};  // `for LOCK` or `in FUNCTION`
  Names calls = {};  // STRUCT.FIELD, or the name of a variable
  std::vector<const FunctionDecl *> names = {};
  Names symbols = {};  // that its assembly goes to, of no body that is read
};

// Each by its name; null for a symbol that only assembly has.
using Functions =
    absl::btree_map<std::string, const FunctionDecl *absl_nullable>;

// What a function outside fs/fuse may do, and what it leads to.
struct Reach {
  Names waits = {};
  Names calls = {};
  bool is_read = false;
  bool comes_to_unread = false;  // itself too
  // Those that it names, or a static function that it leads to by no other of
  // these.
  Functions names = {};
  Names named_in = {};

  // One that is not read may wait for anything.
  bool MayWait() const {
    return !waits.empty() || !calls.empty() || comes_to_unread;
  }
};

// The lock that `call` waits for, where `does` is what it does.
std::string LockIn(const LockCall &does, const CallExpr &call) {
  std::string field(does.lock);
  if (field.empty()) {
    const clang::Expr *to = AddressedBy(call.getArg(0));
    field = to == nullptr ? "" : NameOfLvalue(to);
  }
  return absl::StrCat(kFor, does.shared ? kSharedLock : "",
                      field.empty() ? "a lock that is not known" : field);
}

// What `call`, of the function `name`, waits for; empty for none that is known
// by its name.
std::string WaitOf(std::string_view name, const CallExpr &call) {
  const LockCall *does = LockCallOf(name);
  if (does != nullptr) {
    return does->does == Does::kGives || does->does == Does::kTries ||
                   does->does == Does::kShares
               ? ""
               : LockIn(*does, call);
  }
  return absl::StartsWith(name, kFolioWait) ||
                 absl::c_linear_search(kSleeps, name)
             ? absl::StrCat(kIn, name)
             : "";
}

// Whether `name` does no more than its name says, so that it is followed no
// further. What lets go of a super block may end it, what takes a lock and lets
// go of it does something in between, and what goes to a lock from something
// else has to be given that: each of them is followed.
bool IsNoMore(std::string_view name) {
  const LockCall *does = LockCallOf(name);
  if (does == nullptr || absl::StartsWith(name, kFolioWait)) {
    return absl::StartsWith(name, kFolioWait) ||
           absl::c_linear_search(kSleeps, name);
  }
  return does->lock != kSuperLock && does->to.empty() &&
         does->does != Does::kTakesAndGives;
}

// What the assembly of `words` goes to, each as it is written there.
std::vector<std::string_view> GoalsOf(
    const std::vector<std::string_view> &words) {
  std::vector<std::string_view> goals;
  for (size_t at = 1; at < words.size(); ++at) {
    // A label is a number, or `%l` and its name.
    if (absl::c_linear_search(kGoesTo, words[at - 1]) &&
        !absl::ascii_isdigit(static_cast<unsigned char>(words[at].front())) &&
        !absl::StartsWith(words[at], "%l")) {
      goals.push_back(words[at]);
    }
  }
  return goals;
}

// Whether `goal`, as `%c[name]` or `%P2`, is an operand of `assembly` that is a
// function: the statement names that.
bool IsOfFunction(const clang::GCCAsmStmt &assembly, std::string_view goal) {
  if (!absl::ConsumePrefix(&goal, "%")) {
    return false;
  }
  while (!goal.empty() &&
         absl::ascii_isalpha(static_cast<unsigned char>(goal.front()))) {
    goal.remove_prefix(1);
  }
  int number = -1;
  if (absl::ConsumePrefix(&goal, "[")) {
    number = assembly.getNamedOperand(goal.substr(0, goal.find(']')));
  } else if (!absl::SimpleAtoi(goal, &number)) {
    return false;
  }
  // The outputs have the first numbers.
  unsigned outputs = assembly.getNumOutputs();
  if (std::cmp_less(number, outputs) ||
      std::cmp_greater_equal(number, outputs + assembly.getNumInputs())) {
    return false;
  }
  const clang::Expr *e =
      assembly.getInputExpr(static_cast<unsigned>(number) - outputs);
  if (const clang::Expr *addressed = AddressedBy(e->IgnoreParenCasts())) {
    e = addressed;
  }
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(e->IgnoreParenCasts());
  return ref != nullptr && llvm::isa<FunctionDecl>(ref->getDecl());
}

// Whether no kernel has a call of `f`: the build fails where one is left, as of
// what a BUILD_BUG_ON calls.
bool IsNever(const FunctionDecl &f) {
  const auto *attribute = f.getAttr<clang::ErrorAttr>();
  return attribute != nullptr && attribute->isError();
}

class Outsides {
 public:
  Outsides(const FuseProgram &fuse, std::span<clang::ASTContext *const> others)
      : fuse_(fuse) {
    for (clang::ASTContext *absl_nonnull one : others) {
      for (const clang::Decl *absl_nonnull d :
           one->getTranslationUnitDecl()->decls()) {
        const auto *f = llvm::dyn_cast<FunctionDecl>(d);
        // One that is static is of its own file, whatever it is called.
        if (f != nullptr && f->doesThisDeclarationHaveABody() &&
            f->isExternallyVisible()) {
          bodies_.try_emplace(f->getName().str(), f);
        }
      }
    }
  }

  // What `f`, which is not of fs/fuse, may wait for and call.
  Reach ReachOf(const FunctionDecl *absl_nullable f) {
    if (f == nullptr) {
      return {.comes_to_unread = true};
    }
    const FunctionDecl *self = BodyOf(*f);
    Reach reach = {.is_read = self != nullptr};
    absl::flat_hash_set<const FunctionDecl *> seen;
    std::vector<const FunctionDecl *> work = {f};
    std::vector<const FunctionDecl *> further;  // past what it names
    for (bool is_first = true; !work.empty();) {
      const FunctionDecl *one = work.back();
      work.pop_back();
      const FunctionDecl *body = BodyOf(*one);
      reach.comes_to_unread = reach.comes_to_unread || body == nullptr;
      if (is_first && body != self &&
          (body == nullptr || body->isExternallyVisible())) {
        reach.names.try_emplace(std::string(NameOf(one)), one);
        further.push_back(one);
      } else if (body != nullptr && seen.insert(body).second) {
        AddItself(Of(*body), reach, work);
      }
      if (work.empty() && is_first) {
        is_first = false;
        work = std::exchange(further, {});
      }
    }
    return reach;
  }

  // Whether what was asked for has a BUG or a WARN.
  bool has_bug() const { return has_bug_; }

  // What `stmts` do.
  Itself In(std::span<const Stmt *const> stmts) {
    Itself itself;
    for (const Stmt *absl_nonnull s : stmts) {
      if (const auto *call = llvm::dyn_cast<CallExpr>(s); call != nullptr) {
        AddCall(*call, itself);
      } else if (const auto *assembly = llvm::dyn_cast<clang::GCCAsmStmt>(s)) {
        AddAssembly(*assembly, itself);
      }
      for (const FunctionDecl *absl_nonnull cleanup : CleanupsOf(*s)) {
        AddNamed(*cleanup, itself);
      }
      const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
      const auto *named = ref == nullptr
                              ? nullptr
                              : llvm::dyn_cast<FunctionDecl>(ref->getDecl());
      if (named != nullptr) {
        AddNamed(*named, itself);
      }
    }
    return itself;
  }

 private:
  void AddNamed(const FunctionDecl &named, Itself &itself) const {
    if (fuse_.Ours(&named) == nullptr && named.getBuiltinID() == 0 &&
        !IsNever(named) && !IsNoMore(NameOf(&named))) {
      itself.names.push_back(&named);
    }
  }

  // Adds what `assembly` goes to.
  void AddAssembly(const clang::GCCAsmStmt &assembly, Itself &itself) {
    std::string text = assembly.getAsmString();
    std::vector<std::string_view> words =
        absl::StrSplit(text, absl::ByAnyChar(" \t\n;,\"()"), absl::SkipEmpty());
    for (std::string_view goal : GoalsOf(words)) {
      if (auto it = bodies_.find(goal); it != bodies_.end()) {
        itself.names.push_back(it->second);
      } else if (absl::ascii_isalpha(static_cast<unsigned char>(goal[0])) ||
                 goal[0] == '_') {
        itself.symbols.emplace(goal);
      } else if (!IsOfFunction(assembly, goal)) {
        itself.calls.insert(std::string(kNotKnown));
      }
    }
    if (absl::c_linear_search(words, kFaults)) {
      itself.calls.insert("what handles a fault");
    }
    has_bug_ = has_bug_ || absl::c_any_of(kOfBug, [&](std::string_view one) {
                 return absl::c_linear_search(words, one);
               });
  }

  // Adds what `does` does to `reach`, and whom it names to `work`.
  static void AddItself(const Itself &does, Reach &reach,
                        std::vector<const FunctionDecl *> &work) {
    reach.waits.insert(does.waits.begin(), does.waits.end());
    reach.calls.insert(does.calls.begin(), does.calls.end());
    for (const std::string &symbol : does.symbols) {
      reach.names.try_emplace(symbol, nullptr);
      reach.comes_to_unread = true;
    }
    absl::c_copy(does.names, std::back_inserter(work));
  }

  static void AddCall(const CallExpr &call, Itself &itself) {
    const FunctionDecl *callee = call.getDirectCallee();
    if (callee == nullptr) {
      const clang::MemberExpr *member = MemberOf(call.getCallee());
      std::string by =
          member == nullptr ? CalledBy(call) : NameOfField(FieldOf(member));
      itself.calls.insert(by.empty() ? std::string(kNotKnown) : by);
    } else if (std::string wait = WaitOf(NameOf(callee), call); !wait.empty()) {
      itself.waits.insert(wait);
    }
  }

  const FunctionDecl *absl_nullable BodyOf(const FunctionDecl &f) const {
    if (const FunctionDecl *own = f.getDefinition(); own != nullptr) {
      return own;
    }
    auto it = f.isExternallyVisible() ? bodies_.find(f.getName().str())
                                      : bodies_.end();
    return it == bodies_.end() ? nullptr : it->second;
  }

  const Itself &Of(const FunctionDecl &body) {
    auto it = itself_.find(&body);
    if (it == itself_.end()) {
      Statements parts;
      parts.TraverseStmt(body.getBody());
      it = itself_.emplace(&body, In(parts.all)).first;
    }
    return it->second;
  }

  const FuseProgram &fuse_;
  absl::flat_hash_map<std::string, const FunctionDecl *> bodies_;
  absl::flat_hash_map<const FunctionDecl *, Itself> itself_;
  bool has_bug_ = false;
};

// What fs/fuse does in a function that the rest of the kernel calls, and in
// what that leads to.
struct Ours {
  Names sleeps = {};  // `in FUNCTION`
  Names calls = {};   // as Itself has them
  Functions to = {};
};

Ours OursOf(const FuseProgram &program, const Askers &askers,
            Outsides &outsides, const FuseFunction &f) {
  Ours ours;
  LeadsTo(program, askers, f, [&](const FuseFunction &one) {
    Itself itself = outsides.In(one.stmts);
    for (const FunctionDecl *absl_nonnull named : itself.names) {
      ours.to.try_emplace(std::string(NameOf(named)), named);
    }
    for (const std::string &symbol : itself.symbols) {
      ours.to.try_emplace(symbol, nullptr);
    }
    ours.calls.merge(itself.calls);
    // The locks that it takes itself have rows `takes` (locks.h).
    absl::c_copy_if(
        itself.waits, std::inserter(ours.sleeps, ours.sleeps.end()),
        [](std::string_view wait) { return absl::StartsWith(wait, kIn); });
    return false;  // Each of them is asked.
  });
  return ours;
}

// Adds to `reaches` what each function that one of them names may do, and to
// each who names it.
void AddNamed(Outsides &outsides,
              absl::btree_map<std::string, Reach> &reaches) {
  std::vector<std::string> work;
  for (const auto &[name, reach] : reaches) {
    work.push_back(name);
  }
  while (!work.empty()) {
    std::string by = std::move(work.back());
    work.pop_back();
    Functions names = reaches.at(by).names;
    for (const auto &[name, to] : names) {
      auto [it, added] = reaches.try_emplace(name);
      if (added) {
        it->second = outsides.ReachOf(to);
        work.push_back(name);
      }
      it->second.named_in.insert(by);
    }
  }
}

// Adds to `ours` the functions outside fs/fuse that it may wait in, and to
// `reaches` what each of those that it leads to may do.
void AddWaitedIn(Outsides &outsides, Ours &ours,
                 absl::btree_map<std::string, Reach> &reaches) {
  for (const auto &[name, to] : ours.to) {
    auto [it, added] = reaches.try_emplace(name);
    if (added) {
      it->second = outsides.ReachOf(to);
    }
    if (it->second.MayWait()) {
      ours.sleeps.insert(absl::StrCat(kIn, name));
    }
  }
}

// ` | may call STRUCT.FIELD, STRUCT.FIELD`; empty for none.
std::string CallsText(const Names &calls) {
  return calls.empty()
             ? ""
             : absl::StrCat(" | may call ", absl::StrJoin(calls, ", "));
}

// ` | may wait for LOCK, LOCK` of those of `waits` that begin with `how`; empty
// for none.
std::string WaitsText(const Names &waits, std::string_view how) {
  std::vector<std::string_view> of;
  for (std::string_view wait : waits) {
    if (absl::ConsumePrefix(&wait, how)) {
      of.push_back(wait);
    }
  }
  return of.empty()
             ? ""
             : absl::StrCat(" | may wait ", how, absl::StrJoin(of, ", "));
}

// The row of `name`, a function outside fs/fuse, which may do `reach`.
std::string OutsideRow(std::string_view kernel, std::string_view name,
                       const Reach &reach) {
  std::string does = " | is not read";
  if (reach.is_read) {
    does = absl::StrCat(
        WaitsText(reach.waits, kFor), WaitsText(reach.waits, kIn),
        CallsText(reach.calls),
        reach.comes_to_unread ? " | may come to what is not read" : "");
  }
  return absl::StrCat(kernel, " outside ", name, does,
                      reach.named_in.empty() ? "" : " | named in ",
                      absl::StrJoin(reach.named_in, ", "));
}

}  // namespace

std::vector<std::string> OutsideWaitRows(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::span<clang::ASTContext *const> others, std::string_view root,
    std::span<const std::string> requests, std::span<const Opcode> opcodes) {
  FuseProgram program(units, root);
  Askers askers(program, requests, opcodes);
  Outsides outsides(program, others);
  absl::btree_map<std::string, Reach> reaches;
  Names rows;
  for (const FuseFunction *absl_nonnull f :
       Roots(program, askers, /*called_only=*/false)) {
    Names notified = NotificationsOf(askers, f->where);
    Ours ours = OursOf(program, askers, outsides, *f);
    AddWaitedIn(outsides, ours, reaches);
    if (!ours.sleeps.empty() || !ours.calls.empty()) {
      rows.insert(absl::StrCat(
          kernel, " locks ", f->where, notified.empty() ? "" : " for ",
          absl::StrJoin(notified, ","), WaitsText(ours.sleeps, kIn),
          CallsText(ours.calls)));
    }
  }
  AddNamed(outsides, reaches);
  for (const auto &[name, reach] : reaches) {
    if (reach.MayWait()) {
      rows.insert(OutsideRow(kernel, name, reach));
    }
  }
  if (outsides.has_bug()) {
    rows.insert(OutsideRow(kernel, "BUG", Reach{}));
  }
  return {rows.begin(), rows.end()};
}

}  // namespace dcfs
