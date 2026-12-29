// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Each function that nothing here calls is run (LockRunner), and what it calls
// with it. What keeps the number of paths small, IsLeft, Joined and Arrived,
// can only add a set of locks that no path has, or a refusal, and take none
// away.
//
// Taken for granted: memory that others have too stays what it is while a path
// runs, so `dentry->d_inode` is one inode; a variable of the path's own does
// not (Losing). And what an operation does with a lock that it is called with
// (Pointed).
#include "kernel/extract/caller_locks.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <ranges>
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
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/lock_runner.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/reply_runner.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::CallExpr;
using clang::Expr;
using clang::Stmt;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

// What a path learned of what is the same as what: `+` or `-`, for that it is
// or is not, then this, the one, ` and ` and the other. Where the other is `&`
// and a number, that the one has a bit of that number.
constexpr std::string_view kSame = "same ";
constexpr std::string_view kAnd = " and ";
constexpr std::string_view kAndBits = " and & ";
// What a base is that is such a number of bits with others set: this, those and
// the number.
constexpr std::string_view kWith = "with ";
// What a base is that holds an operation, before its STRUCT.FIELD.
constexpr std::string_view kOperation = "operation ";
// What stands for the locks of who calls a function, before its name.
constexpr std::string_view kOfCaller = "what calls ";
// What stands between a lock's field and what it is of.
constexpr std::string_view kOf = " of ";
// What stands between the name that a function has for something and the
// function, where no path leads to it from what the first one was given.
constexpr std::string_view kIn = " in ";

// A path that comes to a block of a loop so often forgets what is not of a
// lock, and the numbers that it counts. With 200 lookup_open of 7.3 is refused,
// as it forgets by what it took the lock before it lets go of it.
constexpr int kForgets = 400;

// The functions of fs/fuse in its tables of operations, by STRUCT.FIELD.
struct OfOperation {
  std::vector<const FuseFunction *> functions = {};
  // How many tables of fs/fuse have something there, and how many have nothing.
  int set = 0;
  int unset = 0;
};
using Operations = absl::btree_map<std::string, OfOperation>;

// Adds the function `value`, which a table has as `operation`. Whether it is
// one of `fuse`.
bool AddOperation(const FuseProgram &fuse, const std::string &operation,
                  const Expr &value, Operations &operations) {
  OfOperation &of = operations[operation];
  ++(llvm::isa<clang::ImplicitValueInitExpr>(value) ? of.unset : of.set);
  const auto *ref =
      llvm::dyn_cast<clang::DeclRefExpr>(value.IgnoreParenCasts());
  const FuseFunction *f =
      ref == nullptr
          ? nullptr
          : fuse.Ours(llvm::dyn_cast<clang::FunctionDecl>(ref->getDecl()));
  if (f != nullptr && !absl::c_linear_search(of.functions, f)) {
    of.functions.push_back(f);
  }
  return f != nullptr;
}

// What fs/fuse has in its tables of operations.
Operations OperationsOf(const FuseProgram &fuse) {
  Operations operations;
  absl::flat_hash_set<std::string> records;  // that have one of its functions
  for (const clang::VarDecl *absl_nonnull var : fuse.variables()) {
    const auto *list = var->hasInit()
                           ? llvm::dyn_cast<clang::InitListExpr>(var->getInit())
                           : nullptr;
    const clang::RecordDecl *record = var->getType()->getAsRecordDecl();
    if (list == nullptr || record == nullptr) {
      continue;
    }
    std::string name = record->getName().str();
    for (const auto &[field, value] : FieldsOf(list)) {
      if (value->getType()->isFunctionPointerType() &&
          AddOperation(fuse, absl::StrCat(name, ".", field), *value,
                       operations)) {
        records.insert(name);
      }
    }
  }
  absl::erase_if(operations, [&](const auto &one) {
    return !records.contains(one.first.substr(0, one.first.find('.')));
  });
  return operations;
}

// The field that `call` calls what it has; empty where it calls no such.
std::string OperationOf(const CallExpr &call) {
  const auto *member = llvm::dyn_cast<clang::MemberExpr>(
      call.getCallee()->IgnoreParenImpCasts());
  if (member == nullptr) {
    return "";
  }
  const clang::FieldDecl *field = FieldOf(member);
  return absl::StrCat(OwnerOf(field), ".", field->getName().str());
}

// Which functions only read what a parameter points to, as far as they are of
// the program; another says so by a parameter that is const.
class Readers {
 public:
  explicit Readers(const FuseProgram &program) : program_(program) {}

  bool OnlyReads(const clang::FunctionDecl &callee, unsigned i) {
    if (i >= callee.getNumParams()) {
      return false;
    }
    const FuseFunction *ours = program_.Ours(&callee);
    if (ours == nullptr) {
      return IsConst(callee.getParamDecl(i)->getType());
    }
    auto [it, is_new] = reads_.try_emplace({ours, i}, false);
    if (is_new) {
      it->second = Finds({ours, i});
    }
    return it->second;
  }

 private:
  using Param = std::pair<const FuseFunction *, unsigned>;

  // Whether `type` is a pointer to what is const.
  static bool IsConst(clang::QualType type) {
    return type->isPointerType() && type->getPointeeType().isConstQualified();
  }

  bool Finds(Param first) const {
    absl::flat_hash_set<Param> seen = {first};
    std::vector<Param> work = {first};
    while (!work.empty()) {
      auto [f, i] = work.back();
      work.pop_back();
      const clang::ParmVarDecl &param = *f->decl->getParamDecl(i);
      if (IsConst(param.getType())) {
        continue;
      }
      std::optional<std::vector<Param>> passed = Passed(*f, param);
      if (!passed.has_value()) {
        return false;
      }
      absl::c_copy_if(*passed, std::back_inserter(work), [&](const Param &one) {
        return seen.insert(one).second;
      });
    }
    return true;
  }

  static bool Is(const Expr &e, const clang::ParmVarDecl &param) {
    const auto *ref =
        llvm::dyn_cast<clang::DeclRefExpr>(e.IgnoreParenImpCasts());
    return ref != nullptr && ref->getDecl() == &param;
  }

  // Whether `s` loads a field of what `param` points to.
  static bool LoadsFrom(const Stmt &s, const clang::ParmVarDecl &param) {
    const auto *load = llvm::dyn_cast<clang::ImplicitCastExpr>(&s);
    if (load == nullptr || load->getCastKind() != clang::CK_LValueToRValue) {
      return false;
    }
    const auto *member =
        llvm::dyn_cast<clang::MemberExpr>(load->getSubExpr()->IgnoreParens());
    while (member != nullptr && !member->isArrow()) {
      member =
          llvm::dyn_cast<clang::MemberExpr>(member->getBase()->IgnoreParens());
    }
    return member != nullptr && Is(*member->getBase(), param);
  }

  // How often `call` is given `param` where it is known to only read it, or
  // where `passed` has then whom to ask.
  int Known(const CallExpr &call, const clang::ParmVarDecl &param,
            std::vector<Param> &passed) const {
    const clang::FunctionDecl *callee = call.getDirectCallee();
    const FuseFunction *to = program_.Ours(callee);
    int known = 0;
    for (unsigned i = 0; i < call.getNumArgs(); ++i) {
      const Expr &given = *call.getArg(i);
      bool ours = to != nullptr && i < callee->getNumParams();
      if (!Is(given, param) || (!ours && !IsConst(given.getType()))) {
        continue;
      }
      ++known;
      if (ours) {
        passed.emplace_back(to, i);
      }
    }
    return known;
  }

  // What `f` passes `param` on to; nothing where it does more with it than to
  // load from it.
  std::optional<std::vector<Param>> Passed(
      const FuseFunction &f, const clang::ParmVarDecl &param) const {
    int uses = 0;
    int known = 0;
    std::vector<Param> passed;
    for (const Stmt *absl_nonnull s : f.stmts) {
      const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
      uses += ref != nullptr && ref->getDecl() == &param ? 1 : 0;
      known += LoadsFrom(*s, param) ? 1 : 0;
      if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
        known += Known(*call, param, passed);
      }
    }
    return uses == known ? std::optional(std::move(passed)) : std::nullopt;
  }

  const FuseProgram &program_;
  absl::flat_hash_map<Param, bool> reads_;
};

// What is found of functions as they are run, for all that call them.
struct Found {
  // Whether one leaves the locks as they were (IsLeft).
  absl::flat_hash_map<std::string, bool> leaves = {};
  // The locks that are held when a function of fs/fuse is called.
  LockSets calls = {};
};

struct CallersKnown {
  LocksKnown locks;
  const Operations *absl_nonnull operations;
  Readers *absl_nonnull readers;
  Found *absl_nonnull found;
};

// ---- What is the same ----

bool IsFact(std::string_view note) {
  return absl::StartsWith(note.substr(1), kSame);
}

// What `fact` says is the same or not.
std::pair<std::string_view, std::string_view> BothOf(std::string_view fact) {
  return absl::StrSplit(fact.substr(1 + kSame.size()),
                        absl::MaxSplits(kAnd, 1));
}

bool IsOfBit(std::string_view what) { return absl::StartsWith(what, "&"); }

// The number `(A & kept) | set`, of the number `of` that a path leads to.
struct Bits {
  std::string of;
  int64_t kept = -1;  // every bit
  int64_t set = 0;
};

// What `said`, of a base, says of its bits; nothing where that is no number of
// this kind.
std::optional<Bits> BitsOf(std::string_view said) {
  if (absl::StartsWith(said, kPath)) {
    return Bits{.of = std::string(said)};
  }
  Bits bits;
  bool known = true;
  if (absl::ConsumePrefix(&said, kWith)) {
    size_t end = said.find(' ');
    known = absl::SimpleAtoi(said.substr(0, end), &bits.set);
    said.remove_prefix(end + 1);
  }
  size_t at = said.rfind(kAndBits);
  if (!known || !absl::StartsWith(said, kSame) ||
      at == std::string_view::npos ||
      !absl::SimpleAtoi(said.substr(at + kAndBits.size()), &bits.kept)) {
    return std::nullopt;
  }
  bits.of = said.substr(kSame.size(), at - kSame.size());
  return bits;
}

// Whether a lock that is `held` is of what `path` leads to.
bool IsLocked(const PathLog &held, std::string_view path) {
  return absl::c_any_of(held, [&](std::string_view lock) {
    return absl::StrContains(lock, absl::StripPrefix(path, kPath));
  });
}

// Forgets which of two are the same where the path has one of them no longer,
// and no lock of it: somebody may have changed what is there by now.
void ForgetSame(State &s, const Val &returned) {
  PathLog log = LogOf(s);
  if (absl::c_none_of(log, IsFact)) {
    return;
  }
  absl::flat_hash_set<std::string> names = {PathOf(s, returned)};
  State reached = s;
  reached.Rename();
  for (const auto &[id, base] : reached.bases) {
    std::string is = PathOf(reached, Val::At(id, 0));
    if (std::optional<Bits> bits = BitsOf(is)) {
      names.insert(std::move(bits->of));
    }
    names.insert(std::move(is));
  }
  PathLog held = HeldBy(s);
  auto has = [&](std::string_view name) {
    return IsOfBit(name) || names.contains(name) || IsLocked(held, name);
  };
  absl::erase_if(log, [&](std::string_view one) {
    if (!IsFact(one)) {
      return false;
    }
    auto [a, b] = BothOf(one);
    // A lock of the one is a lock of the other.
    bool names_lock = one.front() == '+' && !IsOfBit(b) &&
                      (IsLocked(held, a) || IsLocked(held, b));
    return !names_lock && (!has(a) || !has(b));
  });
  SetLog(s, log);
}

// `s` with less known of what it has than of what `returned` is.
State Coarse(State s, const Val &returned) {
  for (auto &[id, base] : s.bases) {
    if (returned.kind == Kind::kPointer && returned.base == id) {
      continue;
    }
    if (!base.lost.empty()) {
      s.Lose(id);
    }
    if (base.field.empty()) {
      base.nonzero = false;
      base.was_read = false;
    }
  }
  return s;
}

// The lock that `s` has of what is the same as what `lock` is of; `lock` where
// there is none.
std::string HeldAs(const State &s, const std::string &lock) {
  PathLog held = HeldBy(s);
  if (held.contains(lock)) {
    return lock;
  }
  for (std::string_view one : LogOf(s)) {
    if (!IsFact(one) || one.front() != '+' || IsOfBit(BothOf(one).second)) {
      continue;
    }
    std::string a =
        absl::StrCat(kOf, absl::StripPrefix(BothOf(one).first, kPath));
    std::string b =
        absl::StrCat(kOf, absl::StripPrefix(BothOf(one).second, kPath));
    for (const std::string &as : {absl::StrReplaceAll(lock, {{a, b}}),
                                  absl::StrReplaceAll(lock, {{b, a}})}) {
      if (held.contains(as)) {
        return as;
      }
    }
  }
  return lock;
}

// How many `'` follow each place in `text` where `name` begins a path, by where
// they begin: so many times has the variable changed since.
std::vector<std::pair<size_t, size_t>> AgesIn(std::string_view text,
                                              std::string_view name) {
  std::vector<std::pair<size_t, size_t>> ages;
  std::string begins = absl::StrCat(" ", name);
  for (size_t at = text.find(begins); at != std::string_view::npos;
       at = text.find(begins, at + 1)) {
    size_t from = at + begins.size();
    size_t to = std::min(text.find_first_not_of('\'', from), text.size());
    if (absl::StartsWith(text.substr(to), "->")) {
      ages.emplace_back(from, to - from);
    }
  }
  return ages;
}

// Makes each path that begins with `name` in `texts` one of what the variable
// had before; whether there is one. Those that were so are still told apart, by
// as few `'` as that takes, or a loop would have no end.
bool Outdate(std::string_view name, std::span<std::string *const> texts) {
  absl::btree_set<size_t> ages;
  for (const std::string *absl_nonnull text : texts) {
    for (const auto &[at, age] : AgesIn(*text, name)) {
      ages.insert(age);
    }
  }
  for (std::string *absl_nonnull text : texts) {
    for (const auto &[at, age] :
         std::ranges::reverse_view(AgesIn(*text, name))) {
      auto place = std::distance(ages.begin(), ages.find(age));
      text->replace(at, age, std::string(static_cast<size_t>(place) + 1, '\''));
    }
  }
  return !ages.empty();
}

// ---- What is held ----

// Whether `f` can hand a folio to who calls it: it returns one, or is given
// where to put one.
bool HandsFolio(const clang::FunctionDecl &f) {
  return IsFolio(f.getReturnType()) ||
         absl::c_any_of(
             f.parameters(), [](const clang::ParmVarDecl *absl_nonnull one) {
               clang::QualType type = one->getType();
               if (!type->isPointerType() || IsFolio(type)) {
                 return false;
               }
               clang::QualType to = type->getPointeeType();
               const clang::RecordDecl *record =
                   to->getAsRecordDecl() == nullptr
                       ? nullptr
                       : to->getAsRecordDecl()->getDefinition();
               return IsFolio(to) ||
                      (record != nullptr &&
                       absl::c_any_of(
                           record->fields(),
                           [](const clang::FieldDecl *absl_nonnull field) {
                             return IsFolio(field->getType());
                           }));
             });
}

// The locks of `now` that `f` returns with, that was called with `held`.
PathLog Settled(const clang::FunctionDecl &f, const PathLog &held,
                PathLog now) {
  if (HandsFolio(f)) {
    return now;
  }
  auto is_folio = [](std::string_view lock) {
    return absl::StartsWith(lock, kFolioLock);
  };
  // One that it took and does not hand on, it let go of
  // (LockRunner::Returned).
  absl::erase_if(now, [&](const std::string &lock) {
    return is_folio(lock) && !held.contains(lock);
  });
  // Nor does it let go of one that it is not given.
  if (absl::c_none_of(f.parameters(),
                      [](const clang::ParmVarDecl *absl_nonnull one) {
                        return IsFolio(one->getType());
                      })) {
    absl::c_copy_if(held, std::inserter(now, now.end()), is_folio);
  }
  return now;
}

// Whether `held` has one lock of `kind`, and its name was made up.
bool HasOneMadeUp(const PathLog &held, std::string_view kind) {
  auto is = [&](std::string_view one) { return absl::StartsWith(one, kind); };
  return absl::c_count_if(held, is) == 1 &&
         absl::StrContains(*absl::c_find_if(held, is), kIn);
}

// The name of `lock`, held when `f` is called with what `paths` lead to, for
// who reads `f`.
std::string NameFor(const FuseFunction &f, const std::string &lock,
                    const std::vector<std::string> &paths) {
  size_t of = lock.find(kOf);
  if (absl::StartsWith(lock, kOfCaller) || of == std::string::npos) {
    return lock;
  }
  std::string field = lock.substr(0, of);
  std::string_view what = std::string_view(lock).substr(of + kOf.size());
  for (unsigned i = 0; i < paths.size() && i < f.decl->getNumParams(); ++i) {
    std::string_view rest = what;
    if (!paths[i].empty() && absl::ConsumePrefix(&rest, paths[i]) &&
        (rest.empty() || absl::StartsWith(rest, "->"))) {
      return absl::StrCat(field, kOf, f.decl->getParamDecl(i)->getName().str(),
                          rest);
    }
  }
  return field;
}

class CallerRunner : public LockRunner {
 public:
  CallerRunner(const CallersKnown &known, const FuseFunction &f, PathLog given)
      : LockRunner(known.locks, f, std::move(given)), known_(known) {}

  // The locks that are held when a function of fs/fuse is called.
  const LockSets &calls() const { return calls_; }

 protected:
  std::optional<Val> Loaded(State &s, const Val &address,
                            std::string_view name) override;
  std::optional<Outcomes> Named(State &s, std::string_view name,
                                const CallExpr *absl_nonnull call,
                                const std::vector<Val> &given) override;
  void Arrived(State &s, int times) override;
  Val Computed(State &s, const clang::BinaryOperator *absl_nonnull e,
               const Val &v, const Val &left, const Val &right) override;
  Val Changed(State &s, const clang::BinaryOperator *absl_nonnull e,
              const Val &after, const Val &before, const Val &more) override;
  void Learned(State &s, const Val &v, bool nonzero) override;
  Val Narrowed(State &s, const Val &v, const Expr &from) override;
  void Losing(State &s, int base) const override;
  Outcomes GetFolio(State s, const Val &flags, bool page,
                    const std::vector<Val> &given) override;
  std::optional<Outcomes> Told(State &s, std::string_view name,
                               const std::vector<Val> &given) override;
  Outcomes RunOnce(State s, const FuseFunction &f,
                   const std::vector<Val> &given) override;
  Outcomes Give(State s, const LockCall &does,
                const std::string &given) override;

 private:
  // `left & right` or `left | right`, where it is a path's and a constant.
  std::optional<Val> OfBits(State &s, const clang::BinaryOperator &e,
                            const Val &left, const Val &right) const;
  // What a function is given, as far as paths lead to it.
  struct Blind {
    State state = {};
    std::vector<Val> given = {};
    std::string key = {};  // by which two that are the same are found
  };

  // The ends of `call`, of what a pointer has; nothing where it is not known.
  std::optional<Outcomes> Pointed(State &s, const CallExpr &call,
                                  const std::vector<Val> &given);
  // Adds what is held when a path calls `operation` with `given`.
  void AddCall(const State &s, const std::string &operation,
               const std::vector<Val> &given);
  // The ends of `call`, of `f`, which makes a guard.
  Outcomes Guarded(State s, const FuseFunction &f, const CallExpr &call,
                   const std::vector<Val> &given);

  // Whether `f` leaves the locks as they were, whatever it is given.
  bool IsLeft(const State &s, const FuseFunction &f,
              const std::vector<Val> &given);
  bool RunsSo(const FuseFunction &f, const Blind &blind);
  static Blind BlindOf(const State &s, const FuseFunction &f,
                       const std::vector<Val> &given);
  // Has `one`, which `parameter` is given, in `blind`.
  static void AddGiven(const State &s, const Val &one, std::string path,
                       Blind &blind);
  // What of `given` `f` may change: of a variable that it only reads, what that
  // leads to.
  std::vector<Val> MayChange(const State &s, const clang::FunctionDecl &f,
                             const std::vector<Val> &given) const;
  // The ends of a call of `f`, which is not followed, where it only reads a
  // variable that it is given; nothing where it reads none.
  std::optional<Outcomes> Reading(State &s, const clang::FunctionDecl &f,
                                  const std::vector<Val> &given);
  // Makes up a name for what `f` is given that no path leads to.
  static void NameGiven(State &s, const FuseFunction &f,
                        const std::vector<Val> &given);
  // `out`, where of those that differ only in what they learned to be the same
  // there is one, which knows what each of them knows.
  static Outcomes Joined(Outcomes out);

  const CallersKnown &known_;
  LockSets calls_;
};

// ---- What is loaded and learned ----

std::optional<Val> CallerRunner::Loaded(State &s, const Val &address,
                                        std::string_view name) {
  PathBase &read = s.bases.at(address.base);
  read.was_read = true;
  read.nonzero = true;
  auto operation = known_.operations->find(name);
  if (operation != known_.operations->end()) {
    const OfOperation &of = operation->second;
    return of.set == 0 ? Val::Int(0)
                       : s.New({.nonzero = of.unset == 0,
                                .field = absl::StrCat(kOperation, name)});
  }
  std::string at = PathOf(s, address);
  std::string_view base = at;
  if (name == "dentry.d_sb") {
    // A tree of dentries is of one super block.
    while (absl::ConsumeSuffix(&base, "->d_parent")) {
    }
  }
  return LoadedFrom(s, base, name);
}

// Whether `v`, whose name is `said`, is in a variable, where nobody else can
// change it.
bool IsKept(const State &s, const Val &v, std::string_view said) {
  size_t at = said.find("->");
  return (absl::StrContains(said.substr(0, at), '@') &&
          at == said.rfind("->")) ||
         absl::c_any_of(s.cells, [&](const auto &cell) {
           return cell.second.kind == Kind::kPointer &&
                  cell.second.base == v.base;
         });
}

std::optional<Val> CallerRunner::OfBits(State &s,
                                        const clang::BinaryOperator &e,
                                        const Val &left,
                                        const Val &right) const {
  clang::BinaryOperatorKind op =
      e.isCompoundAssignmentOp()
          ? clang::BinaryOperator::getOpForCompoundAssignment(e.getOpcode())
          : e.getOpcode();
  std::optional<int64_t> number =
      right.kind == Kind::kInt ? right.n : ConstantOf(e.getRHS(), Context());
  std::optional<Bits> bits = BitsOf(PathOf(s, left));
  if ((op != clang::BO_And && op != clang::BO_Or) || !number.has_value() ||
      !bits.has_value() || !IsKept(s, left, PathOf(s, left))) {
    return std::nullopt;
  }
  if (op == clang::BO_And) {
    bits->kept &= *number;
    bits->set &= *number;
  } else {
    bits->kept &= ~*number;
    bits->set |= *number;
  }
  std::string key = absl::StrCat(kSame, bits->of, kAndBits, bits->kept);
  PathLog log = LogOf(s);
  if (bits->kept == 0 || log.contains(absl::StrCat("-", key))) {
    return Val::Int(bits->set);
  }
  if (bits->set != 0) {
    return s.New(
        {.nonzero = true, .field = absl::StrCat(kWith, bits->set, " ", key)});
  }
  return s.New({.nonzero = log.contains(absl::StrCat("+", key)), .field = key});
}

Val CallerRunner::Computed(State &s,
                           const clang::BinaryOperator *absl_nonnull e,
                           const Val &v, const Val &left, const Val &right) {
  if (std::optional<Val> bits = OfBits(s, *e, left, right)) {
    return *bits;
  }
  std::string a = PathOf(s, left);
  std::string b = PathOf(s, right);
  if (v.kind != Kind::kAny || !e->isEqualityOp() ||
      !absl::StartsWith(a, kPath) || !absl::StartsWith(b, kPath)) {
    return LockRunner::Computed(s, e, v, left, right);
  }
  if (b < a) {
    std::swap(a, b);
  }
  std::string key = absl::StrCat(kSame, a, kAnd, b);
  PathLog log = LogOf(s);
  bool equal = e->getOpcode() == clang::BO_EQ;
  if (log.contains(absl::StrCat("+", key))) {
    return Val::Int(equal ? 1 : 0);
  }
  if (log.contains(absl::StrCat("-", key))) {
    return Val::Int(equal ? 0 : 1);
  }
  Val truth = s.New({.field = key});
  truth.kind = Kind::kTruth;
  truth.negated = !equal;
  return truth;
}

Val CallerRunner::Changed(State &s, const clang::BinaryOperator *absl_nonnull e,
                          const Val &after, const Val &before,
                          const Val &more) {
  std::optional<Val> bits = OfBits(s, *e, before, more);
  return bits.has_value() ? *bits
                          : LockRunner::Changed(s, e, after, before, more);
}

void CallerRunner::Learned(State &s, const Val &v, bool nonzero) {
  std::string said(SaidOf(s, v));
  if (absl::StartsWith(said, kSame)) {
    Note(s, absl::StrCat(nonzero != v.negated ? "+" : "-", said));
    return;
  }
  if (said == kIsError && nonzero == v.negated) {
    const std::optional<PathCell> &from = s.bases.at(v.base).from;
    if (from.has_value() && from->second == 0) {
      s.bases.at(from->first).was_read = true;
    }
  }
  LockRunner::Learned(s, v, nonzero);
}

Val CallerRunner::Narrowed(State &s, const Val &v, const Expr &from) {
  // The number of an error fits any.
  const auto *call = llvm::dyn_cast<CallExpr>(from.IgnoreParenCasts());
  return call != nullptr && CalledBy(*call) == "PTR_ERR"
             ? v
             : LockRunner::Narrowed(s, v, from);
}

void CallerRunner::Losing(State &s, int base) const {
  // What the variable had may be another now, of the same name.
  std::string at = PathOf(s, Val::At(base, 0));
  std::string_view name = absl::StripPrefix(at, kPath);
  std::vector<std::string *> named;
  for (auto &[id, one] : s.bases) {
    named.push_back(&one.field);
  }
  PathLog log = LogOf(s);
  std::vector<std::string> notes(log.begin(), log.end());
  for (std::string &one : notes) {
    named.push_back(&one);
  }
  if (Outdate(name, named)) {
    SetLog(s, PathLog(notes.begin(), notes.end()));
  }
}

void CallerRunner::Arrived(State &s, int times) {
  if (times > 0) {
    ForgetSame(s, Val{});
  }
  if (times < kForgets) {
    return;
  }
  PathLog log = LogOf(s);
  absl::erase_if(log, [](std::string_view one) {
    return !IsFact(one) && !absl::StartsWith(one, kHeld) &&
           !absl::StartsWith(one, kGuard);
  });
  SetLog(s, log);
  s.DropShared();
  for (auto &[id, base] : s.bases) {
    if (!base.lost.empty()) {
      s.Lose(id);
    }
    base.was_read = false;
    base.nonzero = base.nonzero && !base.field.empty() &&
                   (!absl::StartsWith(base.field, kPath) || IsMade(base));
  }
  for (auto &[cell, v] : s.cells) {
    if (v.kind != Kind::kPointer && v.kind != Kind::kWithin &&
        v.kind != Kind::kStatic && v.kind != Kind::kError) {
      v = Val{};
    } else if (v.kind == Kind::kPointer && v.n != 0 && !s.IsLocal(v.base)) {
      v = {.kind = Kind::kWithin, .base = v.base};
    }
  }
}

// ---- What is called ----

std::optional<LockRunner::Outcomes> CallerRunner::Named(
    State &s, std::string_view name, const CallExpr *absl_nonnull call,
    const std::vector<Val> &given) {
  const clang::FunctionDecl *callee = call->getDirectCallee();
  if (callee == nullptr) {
    return Pointed(s, *call, given);
  }
  const FuseFunction *ours = known().program().Ours(callee);
  const LockCall *does = LockCallOf(name);
  if (ours != nullptr && !GetsFolio(name) &&
      (does == nullptr || !IsOfBits(*does))) {
    if (!Matters(*ours)) {
      return Reading(s, *callee, given);
    }
    return absl::StartsWith(name, "class_") &&
                   absl::EndsWith(name, "_constructor")
               ? Guarded(std::move(s), *ours, *call, given)
               : RunOnce(std::move(s), *ours, given);
  }
  if (does != nullptr && given.front().IsZero()) {
    return Outcomes();  // No path goes on from a lock of nothing.
  }
  std::optional<Outcomes> out = NotFollowed(s, name, *call, given);
  return out.has_value() ? std::move(out) : Reading(s, *callee, given);
}

std::optional<LockRunner::Outcomes> CallerRunner::Reading(
    State &s, const clang::FunctionDecl &f, const std::vector<Val> &given) {
  for (unsigned i = 0; i < given.size(); ++i) {
    if (given[i].kind == Kind::kPointer && s.IsLocal(given[i].base) &&
        known_.readers->OnlyReads(f, i)) {
      std::vector<Val> changed = MayChange(s, f, given);
      return Left(std::move(s), changed);
    }
  }
  return std::nullopt;
}

std::optional<LockRunner::Outcomes> CallerRunner::Pointed(
    State &s, const CallExpr &call, const std::vector<Val> &given) {
  Val to = s.Get(call.getCallee());
  if (to.kind == Kind::kStatic) {
    const FuseFunction *ours =
        known().program().Ours(llvm::dyn_cast<clang::FunctionDecl>(to.decl));
    return ours != nullptr && Matters(*ours)
               ? std::optional(RunOnce(std::move(s), *ours, given))
               : std::nullopt;
  }
  std::string operation = OperationOf(call);
  std::string_view said = SaidOf(s, to);
  if (operation.empty() && absl::ConsumePrefix(&said, kOperation)) {
    operation = said;
  }
  AddCall(s, operation, given);
  auto gives = [&](std::string_view lock, const Val &of) {
    std::string at = PathOf(s, of);
    Free(s, absl::StrCat(lock, kOf, absl::StripPrefix(at, kPath)));
  };
  // Every one ends in generic_shutdown_super, which lets go of it
  // (fs/super.c).
  if (operation == "file_system_type.kill_sb") {
    gives(kSuperLock, given.front());
  }
  // It unlocks the folio (Documentation/filesystems/locking.rst).
  if ((operation == "address_space_operations.read_folio" ||
       call.getCallee()->IgnoreParenImpCasts()->getType().getAsString() ==
           "filler_t *") &&
      given.size() > 1) {
    gives(kFolioLock, given[1]);
  }
  if (operation != "fs_context_operations.get_tree") {
    return std::nullopt;
  }
  // Its root's super block is locked then
  // (Documentation/filesystems/mount_api.rst).
  std::string at = PathOf(s, given.front());
  GiveOthers(s, given);
  Outcomes out = One(s, {.kind = Kind::kError});
  Hold(s, absl::StrCat(kSuperLock, kOf, absl::StripPrefix(at, kPath),
                       "->root->d_sb"));
  out.push_back({.state = std::move(s), .returned = Val::Int(0)});
  return out;
}

void CallerRunner::AddCall(const State &s, const std::string &operation,
                           const std::vector<Val> &given) {
  auto found = known_.operations->find(operation);
  if (found == known_.operations->end()) {
    return;
  }
  std::vector<std::string> paths;
  paths.reserve(given.size());
  for (const Val &one : given) {
    std::string at = PathOf(s, one);
    paths.emplace_back(absl::StartsWith(at, kPath)
                           ? absl::StripPrefix(at, kPath)
                           : std::string_view());
  }
  for (const FuseFunction *absl_nonnull f : found->second.functions) {
    PathLog held;
    for (const std::string &lock : HeldBy(s)) {
      held.insert(NameFor(*f, lock, paths));
    }
    calls_[f->where].insert(std::move(held));
  }
}

LockRunner::Outcomes CallerRunner::Guarded(State s, const FuseFunction &f,
                                           const CallExpr &call,
                                           const std::vector<Val> &given) {
  PathLog had = HeldBy(s);
  Outcomes out = RunOnce(std::move(s), f, given);
  for (Outcome &one : out) {
    for (const std::string &lock : HeldBy(one.state)) {
      if (!had.contains(lock)) {
        Note(one.state, absl::StrCat(GuardOf(call), lock));
      }
    }
  }
  return out;
}

LockRunner::Outcomes CallerRunner::GetFolio(State s, const Val &flags,
                                            bool page,
                                            const std::vector<Val> &given) {
  if (flags.kind == Kind::kInt) {
    return LockRunner::GetFolio(std::move(s), flags, page, given);
  }
  Outcomes out = LockRunner::GetFolio(s, Val::Int(kFgpLock), page, given);
  absl::c_move(LockRunner::GetFolio(std::move(s), Val::Int(0), page, given),
               std::back_inserter(out));
  return out;
}

std::optional<LockRunner::Outcomes> CallerRunner::Told(
    State &s, std::string_view name, const std::vector<Val> &given) {
  if (given.empty()) {
    return std::nullopt;
  }
  Val first = given.front();
  bool points = first.kind == Kind::kPointer;
  if (name == "IS_ERR" && points && first.n == 0 &&
      s.bases.at(first.base).was_read) {
    return One(std::move(s), Val::Int(0));
  }
  if (name == "ERR_PTR" && s.Truth(first) == true) {
    return One(std::move(s), {.kind = Kind::kError});
  }
  if (name == "get_file" && points && first.n == 0) {
    s.bases.at(first.base).nonzero = true;  // its count was read
  }
  if (name == "get_file" || name == "dget" || (name == "PTR_ERR" && points)) {
    return One(std::move(s), first);
  }
  return LockRunner::Told(s, name, given);
}

LockRunner::Outcomes CallerRunner::Give(State s, const LockCall &does,
                                        const std::string &given) {
  std::string lock = HeldAs(s, given);
  size_t of = lock.find(kOf);
  if (!HeldBy(s).contains(lock) && of != std::string::npos) {
    std::string kind = lock.substr(0, of + kOf.size());
    PathLog held = HeldBy(s);
    if (does.lock == kFolioLock) {
      return One(std::move(s), Val::Int(0));  // of somebody else (GivenBack)
    }
    // A name that was made up says nothing of which it is.
    if (absl::StrContains(lock, kIn) || HasOneMadeUp(held, kind)) {
      if (absl::c_none_of(held, [&](std::string_view one) {
            return absl::StartsWith(one, kind);
          })) {
        Lacks(lock);
      }
      lock = GivenBack(s, does, kind, lock.substr(kind.size()));
      if (Refused()) {
        return {};
      }
    }
  }
  return LockRunner::Give(std::move(s), does, lock);
}

// ---- What is run once ----

LockRunner::Outcomes CallerRunner::RunOnce(State s, const FuseFunction &f,
                                           const std::vector<Val> &given) {
  if (IsLeft(s, f, given)) {
    std::vector<Val> changed = MayChange(s, *f.decl, given);
    return Left(std::move(s), changed);
  }
  NameGiven(s, f, given);
  Outcomes out = Run(f.decl, given, std::move(s));
  for (Outcome &one : out) {
    ForgetSame(one.state, one.returned);
  }
  return Joined(std::move(out));
}

void CallerRunner::NameGiven(State &s, const FuseFunction &f,
                             const std::vector<Val> &given) {
  for (unsigned i = 0; i < given.size() && i < f.decl->getNumParams(); ++i) {
    if (given[i].kind != Kind::kPointer || given[i].n != 0 ||
        s.IsLocal(given[i].base)) {
      continue;
    }
    PathBase &base = s.bases.at(given[i].base);
    if (base.field.empty() || base.field == kNoError) {
      base.was_read = base.was_read || !base.field.empty();
      base.field = absl::StrCat(kPath, f.decl->getParamDecl(i)->getName().str(),
                                kIn, NameOf(f.decl));
    }
  }
}

bool CallerRunner::IsLeft(const State &s, const FuseFunction &f,
                          const std::vector<Val> &given) {
  Blind blind = BlindOf(s, f, given);
  auto [it, is_new] = known_.found->leaves.try_emplace(blind.key, true);
  if (!is_new) {
    return it->second;
  }
  CallerRunner run(known_, f, {});
  bool so = run.RunsSo(f, blind);
  known_.found->leaves[blind.key] = so;
  if (so) {
    for (const auto &[of, held] : run.calls()) {
      known_.found->calls[of].insert(held.begin(), held.end());
    }
  }
  return so;
}

bool CallerRunner::RunsSo(const FuseFunction &f, const Blind &blind) {
  PathLog held = HeldBy(blind.state);
  std::vector<Outcome> out = Run(f.decl, blind.given, blind.state);
  return !Refused() && absl::c_all_of(out, [&](const Outcome &one) {
    return Settled(*f.decl, held, HeldBy(one.state)) == held;
  });
}

CallerRunner::Blind CallerRunner::BlindOf(const State &s, const FuseFunction &f,
                                          const std::vector<Val> &given) {
  PathLog held = HeldBy(s);
  Blind blind = {.key = absl::StrCat(f.where, "|", absl::StrJoin(held, ","))};
  for (const std::string &one : held) {
    Hold(blind.state, one);
  }
  for (unsigned i = 0; i < given.size(); ++i) {
    std::string path = PathOf(s, given[i]);
    if (path.empty() && i < f.decl->getNumParams() &&
        f.decl->getParamDecl(i)->getType()->isPointerType() &&
        (given[i].kind == Kind::kPointer || given[i].kind == Kind::kAny)) {
      path = absl::StrCat(kPath, f.decl->getParamDecl(i)->getName().str(), kIn,
                          NameOf(f.decl));
    }
    AddGiven(s, given[i], std::move(path), blind);
  }
  return blind;
}

void CallerRunner::AddGiven(const State &s, const Val &one, std::string path,
                            Blind &blind) {
  if (one.kind == Kind::kInt || one.kind == Kind::kStatic) {
    blind.given.push_back(one);
    absl::StrAppend(&blind.key, "|",
                    one.kind == Kind::kInt ? absl::StrCat(one.n)
                                           : one.decl->getName().str());
    return;
  }
  absl::StrAppend(&blind.key, "|", path);
  blind.given.push_back(
      path.empty() ? Val{} : blind.state.New({.field = std::move(path)}));
  if (one.kind != Kind::kPointer || one.n != 0 || !s.IsLocal(one.base)) {
    return;
  }
  // What is in a variable that it is given the address of.
  for (const auto &[cell, v] : s.CellsOf(one.base)) {
    std::string in = PathOf(s, v);
    if (v.kind == Kind::kPointer && v.n == 0 && absl::StartsWith(in, kPath) &&
        !s.IsLocal(v.base)) {
      absl::StrAppend(&blind.key, " ", cell.second, "=", in);
      Val named = blind.state.New({.field = std::move(in)});
      blind.state.Put({blind.given.back().base, cell.second}, s.widths.at(cell),
                      named);
    }
  }
}

std::vector<Val> CallerRunner::MayChange(const State &s,
                                         const clang::FunctionDecl &f,
                                         const std::vector<Val> &given) const {
  std::vector<Val> changed;
  for (unsigned i = 0; i < given.size(); ++i) {
    if (given[i].kind != Kind::kPointer || !s.IsLocal(given[i].base) ||
        !known_.readers->OnlyReads(f, i)) {
      changed.push_back(given[i]);
      continue;
    }
    for (const auto &[cell, v] : s.CellsOf(given[i].base)) {
      changed.push_back(v);
    }
  }
  return changed;
}

LockRunner::Outcomes CallerRunner::Joined(Outcomes out) {
  Outcomes joined;
  absl::flat_hash_map<std::string, size_t> at;
  for (Outcome &one : out) {
    PathLog facts;
    PathLog others;
    for (const std::string &note : LogOf(one.state)) {
      (IsFact(note) ? facts : others).insert(note);
    }
    State key = Coarse(one.state, one.returned);
    SetLog(key, others);
    key.frames.push_back({.returned = one.returned});
    key.Rename();
    auto [it, is_new] = at.try_emplace(key.Key(), joined.size());
    if (is_new) {
      joined.push_back(std::move(one));
      continue;
    }
    Outcome &with = joined[it->second];
    PathLog known = LogOf(with.state);
    absl::erase_if(known, [&](const std::string &note) {
      return IsFact(note) && !facts.contains(note);
    });
    with.state = Coarse(std::move(with.state), with.returned);
    SetLog(with.state, known);
  }
  return joined;
}

// ---- The rows ----

// The locks that `f` has when it is called: whatever its caller has, which is
// not known where that is no system call.
PathLog GivenTo(const FuseFunction &f) {
  std::string name(NameOf(f.decl));
  return absl::StrContains(name, "sys_")
             ? PathLog()
             : PathLog({absl::StrCat(kOfCaller, name, " holds")});
}

// Adds what is held where `f` calls fs/fuse to `calls`, or a row for why that
// is not known.
void AddCalls(std::string_view kernel, const FuseFunction &f,
              const CallersKnown &known, LockSets &calls,
              std::vector<std::string> &rows) {
  PathLog given = GivenTo(f);
  std::optional<CallerRunner> run(std::in_place, known, f, given);
  run->Follow(f);
  // A lock that it only lets go of is one that it was given.
  while (!run->lacks().empty() && given.insert(run->lacks()).second) {
    run.emplace(known, f, given);
    run->Follow(f);
  }
  if (!run->why().empty()) {
    rows.push_back(absl::StrCat(kernel, " ", f.where,
                                " not derived: locks: ", run->why()));
  }
  for (const auto &[of, held] : run->calls()) {
    calls[of].insert(held.begin(), held.end());
  }
}

// What makes a function one that is followed.
class Followed {
 public:
  Followed(const FuseProgram &program, const Operations &operations)
      : program_(program), operations_(operations) {}

  // Whether it calls what fs/fuse may have in a table: a variable may have any.
  bool Calls(const FuseFunction &f) const {
    return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
      const auto *call = llvm::dyn_cast<CallExpr>(s);
      if (call == nullptr || CalleeOf(s) != nullptr) {
        return false;
      }
      std::string of = OperationOf(*call);
      auto it = operations_.find(of);
      return of.empty() ||
             (it != operations_.end() && !it->second.functions.empty());
    });
  }

  // Whether it does, or may do something with a lock.
  bool CallsOrLocks(const FuseFunction &f) {
    return Calls(f) || absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
             const auto *call = llvm::dyn_cast<CallExpr>(s);
             const clang::FunctionDecl *callee = CalleeOf(s);
             return call != nullptr && callee != nullptr &&
                    Locks(*call, *callee);
           });
  }

  Lockers &lockers() { return lockers_; }

 private:
  bool Locks(const CallExpr &call, const clang::FunctionDecl &callee) {
    const LockCall *does = LockCallOf(NameOf(&callee));
    return GetsFolio(NameOf(&callee)) || (does != nullptr && IsOfBits(*does)) ||
           (program_.Ours(&callee) == nullptr &&
            (does != nullptr || lockers_.Has(callee) || MayLock(call)));
  }

  const FuseProgram &program_;
  const Operations &operations_;
  Lockers lockers_;
};

// The rows for `calls`.
std::vector<std::string> RowsOf(std::string_view kernel,
                                const LockSets &calls) {
  std::vector<std::string> rows;
  for (const auto &[of, sets] : calls) {
    for (const PathLog &held : sets) {
      rows.push_back(
          absl::StrCat(kernel, " locks ", of, " | is called | holds ",
                       held.empty() ? "nothing" : absl::StrJoin(held, kAnd)));
    }
  }
  return rows;
}

}  // namespace

std::vector<std::string> CallerLockRows(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::span<clang::ASTContext *const> callers, std::string_view root) {
  FuseProgram fuse(units, root);
  Operations operations = OperationsOf(fuse);
  constexpr std::array<std::string_view, 2> kFiles = {"fs/", "mm/"};
  FuseProgram program(callers, root, kFiles);
  Followed which(program, operations);
  auto calls = [&](const FuseFunction &f) { return which.Calls(f); };
  auto calls_or_locks = [&](const FuseFunction &f) {
    return which.CallsOrLocks(f);
  };
  ReplyFunctions matters(program, {}, {}, calls_or_locks);
  ReplyFunctions waiting(program, {}, {}, WaitsForAnswer);
  Askers askers(program, {}, {});
  Functions followed;
  for (const auto &f : program.functions()) {
    if (LeadsTo(program, askers, *f, calls_or_locks)) {
      followed.insert(f.get());
    }
  }
  Sites sites;
  Readers readers(program);
  Found found;
  CallersKnown known = {.locks = {.sites = &sites,
                                  .sends_or_locks = &followed,
                                  .locks = &matters,
                                  .waiting = &waiting,
                                  .askers = &askers,
                                  .lockers = &which.lockers()},
                        .operations = &operations,
                        .readers = &readers,
                        .found = &found};
  std::vector<std::string> refused;
  LockSets all;
  for (const FuseFunction *absl_nonnull f :
       Roots(program, askers, /*called_only=*/true)) {
    // The emergency thaw of every file system: 7.0's lets go of the lock of
    // each super block twice, which is a fault of its own.
    if (NameOf(f->decl) != "do_thaw_all" &&
        LeadsTo(program, askers, *f, calls)) {
      AddCalls(kernel, *f, known, all, refused);
    }
  }
  for (const auto &[of, held] : found.calls) {
    all[of].insert(held.begin(), held.end());
  }
  std::vector<std::string> rows = RowsOf(kernel, all);
  absl::c_move(refused, std::back_inserter(rows));
  absl::c_sort(rows);
  return rows;
}

}  // namespace dcfs
