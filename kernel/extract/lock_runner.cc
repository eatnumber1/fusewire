// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/lock_runner.h"

#include <array>
#include <optional>
#include <ranges>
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
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/reply_runner.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

namespace dcfs {

namespace {

using clang::CallExpr;
using clang::Expr;
using clang::Stmt;
using State = PathState;
using Val = PathValue;
using Kind = PathValue::Kind;

constexpr std::string_view kInodeLock = "inode.i_rwsem";
constexpr std::string_view kMappingLock = "address_space.invalidate_lock";
constexpr std::string_view kPipeLock = "pipe_inode_info.mutex";
// What filemap_grab_folio, filemap_lock_folio and the like come to: in some
// releases its name has another end.
constexpr std::string_view kGetFolio = "__filemap_get_folio";
// The same for a page: none is no error, but null.
constexpr std::string_view kGetPage = "pagecache_get_page";

// By their documentation (include/linux/fs.h, rwsem.h, mutex.h, pagemap.h) and
// what they are written to do (fs/super.c). kShares makes one that is held for
// writing one that is held for reading. kMayTake returns 0 when it has the
// lock, kTries what is not 0, and kStarts, which takes that of a directory's
// dentry, no error (include/linux/namei.h). kReturns returns what has the lock,
// or an error. The constructors are guard's and scoped_guard's
// (include/linux/cleanup.h).
constexpr auto kCalls = std::to_array<LockCall>({
    {.name = "inode_lock", .does = Does::kTakes, .lock = kInodeLock},
    {.name = "inode_lock_nested", .does = Does::kTakes, .lock = kInodeLock},
    {.name = "inode_lock_shared",
     .does = Does::kTakes,
     .shared = true,
     .lock = kInodeLock},
    {.name = "inode_lock_shared_nested",
     .does = Does::kTakes,
     .shared = true,
     .lock = kInodeLock},
    {.name = "inode_lock_killable", .does = Does::kMayTake, .lock = kInodeLock},
    {.name = "inode_lock_shared_killable",
     .does = Does::kMayTake,
     .shared = true,
     .lock = kInodeLock},
    {.name = "inode_trylock", .does = Does::kTries, .lock = kInodeLock},
    {.name = "inode_trylock_shared",
     .does = Does::kTries,
     .shared = true,
     .lock = kInodeLock},
    {.name = "inode_unlock", .does = Does::kGives, .lock = kInodeLock},
    {.name = "inode_unlock_shared",
     .does = Does::kGives,
     .shared = true,
     .lock = kInodeLock},
    {.name = "filemap_invalidate_lock",
     .does = Does::kTakes,
     .lock = kMappingLock},
    {.name = "filemap_invalidate_lock_shared",
     .does = Does::kTakes,
     .shared = true,
     .lock = kMappingLock},
    {.name = "filemap_invalidate_unlock",
     .does = Does::kGives,
     .lock = kMappingLock},
    {.name = "filemap_invalidate_unlock_shared",
     .does = Does::kGives,
     .shared = true,
     .lock = kMappingLock},
    {.name = "start_removing_dentry",
     .does = Does::kStarts,
     .lock = kInodeLock,
     .to = "->d_inode"},
    {.name = "end_removing", .does = Does::kGives, .lock = kInodeLock},
    {.name = "folio_lock", .does = Does::kTakes, .lock = kFolioLock},
    {.name = "__folio_lock", .does = Does::kTakes, .lock = kFolioLock},
    {.name = "__folio_lock_killable",
     .does = Does::kMayTake,
     .lock = kFolioLock},
    {.name = "folio_wait_locked",
     .does = Does::kTakesAndGives,
     .lock = kFolioLock},
    {.name = "folio_wait_locked_killable",
     .does = Does::kTakesAndGives,
     .lock = kFolioLock},
    {.name = "folio_trylock", .does = Does::kTries, .lock = kFolioLock},
    {.name = "folio_unlock", .does = Does::kGives, .lock = kFolioLock},
    {.name = "unlock_page", .does = Does::kGives, .lock = kFolioLock},
    {.name = "folio_end_read", .does = Does::kGives, .lock = kFolioLock},
    {.name = "mutex_lock", .does = Does::kTakes},
    {.name = "mutex_lock_nested", .does = Does::kTakes},
    {.name = "mutex_lock_killable", .does = Does::kMayTake},
    {.name = "mutex_lock_interruptible", .does = Does::kMayTake},
    {.name = "mutex_trylock", .does = Does::kTries},
    {.name = "mutex_unlock", .does = Does::kGives},
    {.name = "down_read", .does = Does::kTakes, .shared = true},
    {.name = "down_read_nested", .does = Does::kTakes, .shared = true},
    {.name = "down_read_killable", .does = Does::kMayTake, .shared = true},
    {.name = "down_read_interruptible", .does = Does::kMayTake, .shared = true},
    {.name = "down_read_trylock", .does = Does::kTries, .shared = true},
    {.name = "up_read", .does = Does::kGives, .shared = true},
    {.name = "down_write", .does = Does::kTakes},
    {.name = "downgrade_write", .does = Does::kShares},
    {.name = "down_write_nested", .does = Does::kTakes},
    {.name = "down_write_killable", .does = Does::kMayTake},
    {.name = "down_write_trylock", .does = Does::kTries},
    {.name = "up_write", .does = Does::kGives},
    {.name = "folio_mark_dirty_lock",
     .does = Does::kTakesAndGives,
     .lock = kFolioLock},
    {.name = "set_page_dirty_lock",
     .does = Does::kTakesAndGives,
     .lock = kFolioLock},
    {.name = "pipe_lock", .does = Does::kTakes, .lock = kPipeLock},
    {.name = "pipe_unlock", .does = Does::kGives, .lock = kPipeLock},
    {.name = "class_mutex_constructor", .does = Does::kTakes},
    {.name = "class_rwsem_read_constructor",
     .does = Does::kTakes,
     .shared = true},
    {.name = "class_rwsem_write_constructor", .does = Does::kTakes},
    {.name = "sget_fc", .does = Does::kReturns, .lock = kSuperLock},
    {.name = "get_tree_nodev",
     .does = Does::kMayTake,
     .lock = kSuperLock,
     .to = "->root->d_sb"},
    {.name = "get_tree_bdev",
     .does = Does::kMayTake,
     .lock = kSuperLock,
     .to = "->root->d_sb"},
    {.name = "get_tree_single",
     .does = Does::kMayTake,
     .lock = kSuperLock,
     .to = "->root->d_sb"},
    {.name = "deactivate_locked_super",
     .does = Does::kGives,
     .lock = kSuperLock},
    {.name = "fc_drop_locked",
     .does = Does::kGives,
     .lock = kSuperLock,
     .to = "->root->d_sb"},
    {.name = "kill_anon_super", .does = Does::kGives, .lock = kSuperLock},
    {.name = "kill_block_super", .does = Does::kGives, .lock = kSuperLock},
    {.name = "kill_litter_super", .does = Does::kGives, .lock = kSuperLock},
});

// Whether a call of `name` may wait for a lock, or lets go of one: not what
// only unlocks a folio, as each copy of a reply does.
bool IsOfLock(std::string_view name) {
  if (GetsFolio(name)) {
    return true;
  }
  const LockCall *does = LockCallOf(name);
  return does != nullptr &&
         (does->does != Does::kGives || does->lock != kFolioLock);
}

// Whether `f` leads to such a call.
bool LeadsToOne(const clang::FunctionDecl &f) {
  absl::flat_hash_set<const clang::FunctionDecl *> seen = {&f};
  std::vector<const clang::FunctionDecl *> work = {&f};
  while (!work.empty()) {
    const clang::FunctionDecl *one = work.back();
    work.pop_back();
    if (IsOfLock(NameOf(one))) {
      return true;
    }
    const clang::FunctionDecl *body = one->getDefinition();
    if (body == nullptr) {
      continue;
    }
    Statements parts;
    parts.TraverseStmt(body->getBody());
    for (const Stmt *absl_nonnull s : parts.all) {
      const clang::FunctionDecl *callee = CalleeOf(s);
      if (callee != nullptr && seen.insert(callee).second) {
        work.push_back(callee);
      }
    }
  }
  return false;
}

// What has a lock in its name, and none that a path may have when it returns,
// or none that waits for more than another processor. iget5_locked is one: it
// may wait until another has made the same inode, which sends no request.
constexpr auto kNoLocks = std::to_array<std::string_view>({
    "__init_rwsem",
    "__mutex_init",
    "_atomic_dec_and_lock",
    "d_alloc_trylock",
    "files_lookup_fd_locked",
    "iget5_locked",
    "inode_is_locked",
    "locks_lock_file_wait",
    "mutex_destroy",
    "posix_lock_file",
    "posix_test_lock",
    "propagate_mount_unlock",
    "rwsem_assert_held",
    "rwsem_assert_held_write",
    "rcu_read_lock",
    "rcu_read_unlock",
    "rwsem_is_locked",
    "spin_lock",
    "spin_unlock",
    "unlock_new_inode",
});

constexpr auto kNoLockPrefixes = std::to_array<std::string_view>(
    {"spin_", "queued_spin_", "rwsem_assert_held", "class_fd_prepare_",
     "__wake_up", "wake_up", "_raw_spin_", "raw_spin_", "trace_", "security_",
     "folio_test_", "__folio_set_locked", "__folio_clear_locked", "folio_set_",
     "lockdep_", "__mmap_lock_trace_", "sb_start_", "lock_is_"});

// Whether `name`, of a function that is not followed, sounds as if it took one.
bool SoundsLikeLock(std::string_view name) {
  // A guard's `lock_ptr` only says what it has (include/linux/cleanup.h).
  return !absl::EndsWith(name, "_lock_ptr") &&
         absl::c_none_of(kNoLockPrefixes,
                         [&](std::string_view one) {
                           return absl::StartsWith(name, one);
                         }) &&
         absl::c_any_of(absl::StrSplit(name, '_'), [](std::string_view word) {
           return word == "lock" || word == "unlock" || word == "trylock" ||
                  word == "locked" || word == "removing" ||
                  word == "creating" || word == "renaming" || word == "dirop";
         });
}

// Whether `parameter` points to a request, or to what has one in it.
bool HasRequest(const clang::ParmVarDecl *absl_nonnull parameter) {
  std::vector<const clang::RecordDecl *> work = {
      RecordOf(parameter->getType())};
  while (!work.empty()) {
    const clang::RecordDecl *record =
        work.back() == nullptr ? nullptr : work.back()->getDefinition();
    work.pop_back();
    if (record == nullptr) {
      continue;
    }
    if (record->getName() == "fuse_args") {
      return true;
    }
    for (const clang::FieldDecl *absl_nonnull field : record->fields()) {
      if (field->getType()->isRecordType()) {
        work.push_back(RecordOf(field->getType()));
      }
    }
  }
  return false;
}

// Whether `e` is a pointer to a lock that a path may have to wait for.
bool IsLock(const Expr *absl_nonnull e) {
  return e->getType()->isPointerType() &&
         (IsRecord(e->getType(), "rw_semaphore") ||
          IsRecord(e->getType(), "mutex"));
}

// Whether `f` only returns what a field of what it is given has, or another
// such function gives.
bool IsAccess(const clang::FunctionDecl &f) {
  const auto *body = llvm::dyn_cast_or_null<clang::CompoundStmt>(f.getBody());
  return body != nullptr && body->size() == 1 &&
         llvm::isa<clang::ReturnStmt>(body->body_front());
}

// `e` as it is written.
std::string Printed(const Expr &e, const clang::ASTContext &context) {
  std::string text;
  llvm::raw_string_ostream out(text);
  e.IgnoreParenImpCasts()->printPretty(out, nullptr,
                                       context.getPrintingPolicy());
  return text;
}

// What is before the name of a lock where one of that name is held.
constexpr std::string_view kAnother = "another ";

// What a base is (kPath), of what a call gave:
constexpr std::string_view kStarted = "a dentry whose parent is locked";
constexpr std::string_view kNewFolio = "is a folio of the cache";
constexpr std::string_view kNextFolio = "is another folio of the cache";
constexpr std::string_view kNewSuper = "is a super block of sget_fc";

std::string NameOfLock(const LockCall &does, std::string_view of) {
  return absl::StrCat(does.shared ? kSharedLock : "", of);
}

// Whether `f` is an entry `name` of a table of functions.
bool IsEntry(const Askers &askers, const FuseFunction &f,
             std::string_view name) {
  return absl::c_any_of(askers.EntriesOf(f.where), [&](std::string_view one) {
    return absl::EndsWith(one, absl::StrCat(".", name));
  });
}

// So often a function is run with the same locks held, each time for something
// else that is known when it is called; from then on it knows nothing but names
// (RunBlind). With 64 fuse_dev_splice_write of 7.0.14 has too many paths, as it
// fills an array in a loop; with 16 or 64 the rows of the others are the same.
constexpr int kMostTimes = 16;

// What a function may know that is given `given` in `s`: all but what no value
// leads to.
std::string KeyOf(State s, const std::vector<Val> &given) {
  s.frames.clear();
  for (const Val &one : given) {
    s.frames.push_back({.returned = one});
  }
  s.Rename();
  return s.Key();
}

// The functions that somebody has other than to call it by its name: the rest
// of the kernel calls them, or a path that is not followed. And those that
// nobody has: what calls them is no part of fs/fuse. And the notifications.
// How often each function is named, and how often it is called.
struct Uses {
  absl::flat_hash_map<const FuseFunction *, int> named;
  absl::flat_hash_map<const FuseFunction *, int> called;
};

void AddUses(const FuseProgram &program, const std::vector<const Stmt *> &stmts,
             Uses &uses) {
  for (const Stmt *absl_nonnull s : stmts) {
    if (const FuseFunction *f = program.Ours(CalleeOf(s))) {
      ++uses.called[f];
    }
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    const auto *to = ref == nullptr
                         ? nullptr
                         : llvm::dyn_cast<clang::FunctionDecl>(ref->getDecl());
    if (const FuseFunction *f = to == nullptr ? nullptr : program.Ours(to)) {
      ++uses.named[f];
    }
  }
}

}  // namespace

bool GetsFolio(std::string_view name) {
  return absl::StartsWith(name, kGetFolio) || name == kGetPage;
}

bool IsOfBits(const LockCall &does) {
  return does.lock == kFolioLock || does.lock == kPipeLock;
}

const LockCall *absl_nullable LockCallOf(std::string_view name) {
  const auto *it = absl::c_find_if(
      kCalls, [&](const LockCall &one) { return one.name == name; });
  return it == kCalls.end() ? nullptr : it;
}

bool IsFolio(clang::QualType type) {
  return type->isPointerType() &&
         (IsRecord(type, "folio") || IsRecord(type, "page"));
}

bool Lockers::Has(const clang::FunctionDecl &f) {
  auto [it, is_new] = known_.try_emplace(f.getCanonicalDecl(), false);
  if (is_new) {
    it->second = LeadsToOne(f);
  }
  return it->second;
}

bool WaitsForAnswer(const FuseFunction &f) {
  bool waits = absl::c_any_of(f.stmts, [](const Stmt *absl_nonnull s) {
    const clang::FunctionDecl *callee = CalleeOf(s);
    return callee != nullptr && NameOf(callee) == "prepare_to_wait_event";
  });
  return waits && absl::c_any_of(f.stmts, [](const Stmt *absl_nonnull s) {
           const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
           return member != nullptr && NameOfLvalue(member) == "fuse_req.waitq";
         });
}

std::string CalledBy(const CallExpr &call) {
  const auto *named =
      llvm::dyn_cast_or_null<clang::NamedDecl>(call.getCalleeDecl());
  return named == nullptr ? "" : named->getNameAsString();
}

bool MayLock(const CallExpr &call) {
  std::string name = CalledBy(call);
  return !absl::c_linear_search(kNoLocks, name) &&
         (SoundsLikeLock(name) || absl::c_any_of(call.arguments(), IsLock));
}

bool IsMade(const PathBase &base) {
  return base.field == kNewFolio || base.field == kNewSuper;
}

std::string PathOf(const State &s, const Val &v) {
  std::string said(SaidOf(s, v));
  if (said.empty() && v.base >= 0 && s.bases.contains(v.base) &&
      s.bases.at(v.base).var != nullptr) {
    const clang::VarDecl &var = *s.bases.at(v.base).var;
    const auto *of =
        llvm::dyn_cast<clang::FunctionDecl>(var.getParentFunctionOrMethod());
    return absl::StrCat(kPath, var.getName().str(), "@",
                        of == nullptr ? "" : std::string(NameOf(of)));
  }
  return said;
}

PathLog HeldBy(const State &s) {
  PathLog held;
  for (std::string_view one : LogOf(s)) {
    if (absl::ConsumePrefix(&one, kHeld)) {
      held.emplace(one);
    }
  }
  return held;
}

void Hold(State &s, std::string_view lock) {
  Note(s, absl::StrCat(kHeld, lock));
}

void Free(State &s, std::string_view lock) {
  PathLog log = LogOf(s);
  log.erase(absl::StrCat(kHeld, lock));
  SetLog(s, log);
}

std::string GuardOf(const Expr &made) {
  return absl::StrCat(kGuard, made.getBeginLoc().getRawEncoding(), " ");
}

absl::btree_set<std::string> NotificationsOf(const Askers &askers,
                                             const std::string &where) {
  absl::btree_set<std::string> found = askers.EntriesOf(where);
  absl::erase_if(found, [](std::string_view one) {
    return !absl::StartsWith(one, "FUSE_NOTIFY_");
  });
  return found;
}

std::string SiteOf(std::string_view where, std::string_view callee) {
  return absl::StrCat(where, " ", callee);
}

Val LockRunner::Argument(State &s, const clang::ParmVarDecl &parameter) {
  for (const std::string &one : given_) {
    Hold(s, one);
  }
  if (IsRecord(parameter.getType(), "fuse_args")) {
    return ReplyRunner::Argument(s, parameter);
  }
  return s.New({.field = absl::StrCat(kPath, parameter.getName().str())});
}

bool LockRunner::RunsSender(const FuseFunction &f) const {
  return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    const FuseFunction *to = known().program().Ours(CalleeOf(s));
    return to != nullptr && to != &f && known().Sends(NameOf(to->decl));
  });
}

std::optional<Val> LockRunner::Loaded(State &s, const Val &address,
                                      std::string_view name) {
  return LoadedFrom(s, SaidOf(s, address), name);
}

std::optional<Val> LockRunner::LoadedFrom(State &s, std::string_view at,
                                          std::string_view name) {
  if (!absl::ConsumePrefix(&at, kPath) || name.empty()) {
    return std::nullopt;
  }
  std::string field = absl::StrCat("->", name == "file.f_mapping"
                                             ? "f_inode->i_mapping"
                                             : name.substr(name.find('.') + 1));
  if (absl::StrContains(at, field)) {
    return std::nullopt;  // a list: what is in it has no name of its own
  }
  // An inode of fs/fuse has a mapping of its own, which its open files have.
  if (name == "address_space.host" && absl::ConsumeSuffix(&at, "->i_mapping")) {
    return s.New({.field = absl::StrCat(kPath, at)});
  }
  return s.New({.field = absl::StrCat(kPath, at, field)});
}

LockRunner::Outcomes LockRunner::RunBlind(State s, const FuseFunction &f,
                                          const std::vector<Val> &given) {
  State blind;
  SetLog(blind, LogOf(s));
  std::vector<Val> names;
  for (const Val &one : given) {
    std::string_view is = SaidOf(s, one);
    if (one.kind == Kind::kStatic) {
      names.push_back(one);
    } else {
      names.push_back(is.empty() ? Val{}
                                 : blind.New({.field = std::string(is)}));
    }
  }
  std::string key = absl::StrCat(f.where, " blind ", KeyOf(blind, names));
  if (ran_.insert(key).second) {
    PathLog held = HeldBy(s);
    for (const Outcome &one : Run(f.decl, names, blind)) {
      if (HeldBy(one.state) != held) {
        Refuse(absl::StrCat("it calls ", NameOf(f.decl),
                            " in too many ways, and that changes the locks"));
      }
    }
  }
  return Left(std::move(s), given);
}

LockRunner::Outcomes LockRunner::RunOnce(State s, const FuseFunction &f,
                                         const std::vector<Val> &given) {
  PathLog held = HeldBy(s);
  // Of a request that it is given it is not to know what is known: it is run
  // once for all.
  if (absl::c_any_of(f.decl->parameters(), HasRequest)) {
    GiveOthers(s, given);
  }
  std::string key = absl::StrCat(f.where, " ", KeyOf(s, given));
  if (!ran_.contains(key)) {
    int times = ++times_[absl::StrCat(f.where, "|", absl::StrJoin(held, ","))];
    if (times > kMostTimes) {
      return RunBlind(std::move(s), f, given);
    }
    Outcomes out = Run(f.decl, given, s);
    if (absl::c_any_of(out, [&](const Outcome &one) {
          return HeldBy(one.state) != held;
        })) {
      return out;
    }
    ran_.insert(key);
  }
  return Left(std::move(s), given);
}

LockRunner::Outcomes LockRunner::Left(State s, const std::vector<Val> &given) {
  // It leaves the locks as they were, so what else it did is of no concern:
  // one end stands for all.
  GiveOthers(s, given);
  Val returned = s.New();
  return One(std::move(s), returned);
}

absl::btree_set<std::string> LockRunner::OpcodesAt(
    std::string_view callee) const {
  for (const clang::FunctionDecl *absl_nonnull f :
       std::ranges::reverse_view(running_)) {
    const FuseFunction *ours = known().program().Ours(f);
    auto it = ours == nullptr ? sites_.end()
                              : sites_.find(SiteOf(ours->where, callee));
    if (it != sites_.end()) {
      return it->second;
    }
    callee = NameOf(f);
  }
  return {"?"};
}

void LockRunner::AddSent(const State &s, const CallExpr &call,
                         std::string_view opcode) {
  const clang::FunctionDecl *callee = call.getDirectCallee();
  const FuseFunction *by = known().program().Ours(callee);
  LockSets &sets = by != nullptr && waiting_.Matters(*by) ? waits_ : queues_;
  absl::btree_set<std::string> opcodes = {std::string(opcode)};
  if (opcode.empty()) {
    opcodes = OpcodesAt(NameOf(callee));
  }
  for (const std::string &one : opcodes) {
    sets[one].insert(HeldBy(s));
  }
}

std::optional<LockRunner::Outcomes> LockRunner::Answered(
    State &s, const ReplyRequest &request, const CallExpr *absl_nonnull call,
    const std::vector<Val> &given) {
  AddSent(s, *call, known().OpcodeOf(request.Held(s, "opcode")));
  GiveOthers(s, given);
  Val returned = s.New();
  return One(std::move(s), returned);
}

std::optional<LockRunner::Outcomes> LockRunner::Named(
    State &s, std::string_view name, const CallExpr *absl_nonnull call,
    const std::vector<Val> &given) {
  const clang::FunctionDecl *callee = call->getDirectCallee();
  const FuseFunction *ours = known().program().Ours(callee);
  if (ours != nullptr && !NotificationsOf(askers_, ours->where).empty()) {
    // It has rows of its own, of what it does with no lock.
    if (!HeldBy(s).empty()) {
      Refuse("it runs a notification with a lock held");
    }
    GiveOthers(s, given);
    Val returned = s.New();
    return One(std::move(s), returned);
  }
  if (ours != nullptr) {
    return known().Sends(name) || !Matters(*ours)
               ? std::nullopt
               : std::optional(RunOnce(std::move(s), *ours, given));
  }
  return NotFollowed(s, name, *call, given);
}

std::optional<LockRunner::Outcomes> LockRunner::NotFollowed(
    State &s, std::string_view name, const CallExpr &call,
    const std::vector<Val> &given) {
  const LockCall *does = LockCallOf(name);
  if (does == nullptr) {
    return Outside(s, name, call, given);
  }
  if (does->does == Does::kReturns) {
    GiveOthers(s, given);
    return New(std::move(s), does->lock, kNewSuper, {.kind = Kind::kError});
  }
  std::string lock = LockOf(s, *does, call, given.front());
  if (absl::StartsWith(name, "class_")) {
    Note(s, absl::StrCat(GuardOf(call), lock));
  }
  if (does->does == Does::kShares) {
    Free(s, lock);
    Hold(s, absl::StrCat(kSharedLock, lock));
    GiveOthers(s, given);
    return One(std::move(s), Val::Int(0));
  }
  return does->does == Does::kGives ? Give(std::move(s), *does, lock)
                                    : Take(std::move(s), *does, lock);
}

void LockRunner::Cleanup(State &s, const clang::VarDecl &var) {
  const Expr *made = var.getInit();
  if (made == nullptr) {
    return;
  }
  PathLog log = LogOf(s);
  std::string guard = GuardOf(*made->IgnoreParenImpCasts());
  auto it = log.lower_bound(guard);
  if (it == log.end() || !absl::StartsWith(*it, guard)) {
    ReplyRunner::Cleanup(s, var);
    return;
  }
  std::string lock = it->substr(guard.size());
  log.erase(it);
  SetLog(s, log);
  Free(s, lock);
}

void LockRunner::Returned(State &s, const Val & /*returned*/) {
  for (const std::string &one : HeldBy(s)) {
    // Not of a folio, which the last round of a loop may have unlocked, or a
    // copy put another in the place of: a path has it for too long then.
    if (!given_.contains(one) && !absl::StartsWith(one, kFolioLock)) {
      leaves_.insert(one);
    }
  }
}

LockRunner::Outcomes LockRunner::Take(State s, const LockCall &does,
                                      const std::string &lock) {
  Outcomes out;
  if (does.does != Does::kTries) {
    takes_[lock].insert(HeldBy(s));
  }
  if (does.does != Does::kTakes && does.does != Does::kTakesAndGives) {
    out.push_back({.state = s,
                   .returned = does.does == Does::kTries
                                   ? Val::Int(0)
                                   : Val{.kind = Kind::kError}});
  }
  if (HeldBy(s).contains(lock)) {
    if (does.does == Does::kTries) {
      return out;  // A path does not get its own again.
    }
    // Of more folios than two, the others have one name (LockOf).
    if (does.lock != kFolioLock || !absl::StrContains(lock, kAnother)) {
      Refuse(absl::StrCat("it takes `", lock, "` twice"));
    }
  }
  if (does.does == Does::kTakesAndGives) {
    return One(std::move(s), Val::Int(0));
  }
  Hold(s, lock);
  Val taken = Val::Int(does.does == Does::kTries ? 1 : 0);
  if (does.does == Does::kStarts) {
    taken = s.New({.nonzero = true, .field = std::string(kStarted)});
  }
  out.push_back({.state = std::move(s), .returned = taken});
  return out;
}

LockRunner::Outcomes LockRunner::Give(State s, const LockCall & /*does*/,
                                      const std::string &lock) {
  if (!lock.empty() && !HeldBy(s).contains(lock)) {
    lacks_ = lock;
    Refuse(absl::StrCat("it lets go of `", lock, "`, which it does not have"));
  }
  Free(s, lock);
  return One(std::move(s), Val::Int(0));
}

std::string LockRunner::GivenBack(const State &s, const LockCall &does,
                                  std::string_view kind,
                                  std::string_view name) {
  if (does.lock == kFolioLock) {
    // It may be one that whoever called fs/fuse has locked. A path has its own
    // for too long then, never too short.
    return "";
  }
  // What it has of that kind is this one, where it has only one.
  PathLog held = HeldBy(s);
  auto is = [&](std::string_view one) { return absl::StartsWith(one, kind); };
  if (absl::c_count_if(held, is) == 1) {
    return *absl::c_find_if(held, is);
  }
  std::string lock = absl::StrCat(kind, name);
  if (!held.contains(lock)) {
    Refuse(absl::StrCat("it lets go of `", lock, "`, not known which"));
    return "";
  }
  return lock;
}

std::string LockRunner::LockOf(State &s, const LockCall &does,
                               const CallExpr &call, const Val &given) {
  std::string field(does.lock);
  if (field.empty()) {
    const Expr *to = AddressedBy(call.getArg(0));
    field = to == nullptr ? "" : NameOfLvalue(to);
    if (given.kind == Kind::kStatic && field.empty()) {
      return NameOfLock(does, given.decl->getName().str());
    }
  }
  if (given.kind != Kind::kPointer || field.empty()) {
    Refuse("it has a lock that is not known");
    return "";
  }
  std::string_view base = SaidOf(s, given);
  if (absl::ConsumePrefix(&base, kPath)) {
    return NameOfLock(does, absl::StrCat(field, " of ", base, does.to));
  }
  // Called what the function that has it calls it.
  std::string kind = NameOfLock(does, absl::StrCat(field, " of "));
  std::string name = absl::StrCat(Printed(*call.getArg(0), Context()), does.to,
                                  " in ", NameOf(running_.back()));
  if (does.does == Does::kGives) {
    return GivenBack(s, does, kind, name);
  }
  PathLog held = HeldBy(s);
  // Of more than one, each is another.
  while (held.contains(kind + name)) {
    name = absl::StrCat(kAnother, name);
    if (does.lock == kFolioLock) {
      break;  // A path may have as many as a loop has rounds.
    }
  }
  if (does.to.empty()) {
    s.bases.at(given.base).field = absl::StrCat(kPath, name);
  }
  return kind + name;
}

LockRunner::Outcomes LockRunner::GetFolio(State s, const Val &flags, bool page,
                                          const std::vector<Val> &given) {
  if (flags.kind != Kind::kInt) {
    Refuse("it asks for a folio, and whether locked is not known");
  }
  GiveOthers(s, given);
  if ((flags.n & kFgpLock) == 0) {
    Val returned = s.New();
    return One(std::move(s), returned);
  }
  return New(std::move(s), kFolioLock, kNewFolio,
             page ? Val::Int(0) : Val{.kind = Kind::kError});
}

LockRunner::Outcomes LockRunner::New(State s, std::string_view field,
                                     std::string_view name, const Val &none) {
  Outcomes out = One(s, none);
  if (name == kNewFolio && HeldBy(s).contains(absl::StrCat(
                               field, " of ", name.substr(kPath.size())))) {
    name = kNextFolio;  // or a third
  }
  Val made = s.New({.nonzero = true, .field = std::string(name)});
  std::string lock = absl::StrCat(field, " of ", name.substr(kPath.size()));
  takes_[lock].insert(HeldBy(s));
  Hold(s, lock);
  out.push_back({.state = std::move(s), .returned = made});
  return out;
}

std::optional<LockRunner::Outcomes> LockRunner::Told(
    State &s, std::string_view name, const std::vector<Val> &given) {
  if (name == "IS_ERR" && (SaidOf(s, given.front()) == kNewFolio ||
                           SaidOf(s, given.front()) == kNextFolio ||
                           SaidOf(s, given.front()) == kNewSuper ||
                           SaidOf(s, given.front()) == kStarted)) {
    return One(std::move(s), Val::Int(0));
  }
  if (name == "__builtin_expect") {
    return One(std::move(s), given.front());
  }
  // An operation is given what its name says.
  if (name == "iov_iter_rw") {
    if (IsEntry(askers_, root_, "write_iter")) {
      return One(std::move(s), Val::Int(1));
    }
    if (IsEntry(askers_, root_, "read_iter")) {
      return One(std::move(s), Val::Int(0));
    }
  }
  return std::nullopt;
}

std::optional<LockRunner::Outcomes> LockRunner::Outside(
    State &s, std::string_view name, const CallExpr &call,
    const std::vector<Val> &given) {
  // Its flags are what it is given third.
  if (GetsFolio(name) && given.size() > 2) {
    return GetFolio(std::move(s), given[2], name == kGetPage, given);
  }
  if (std::optional<Outcomes> told = Told(s, name, given)) {
    return told;
  }
  const clang::FunctionDecl *callee = call.getDirectCallee();
  const clang::FunctionDecl *body =
      callee == nullptr ? nullptr : callee->getDefinition();
  if (body != nullptr && lockers_.Has(*body)) {
    return Run(body, given, std::move(s));
  }
  if (MayLock(call)) {
    Refuse(
        absl::StrCat("it calls ", CalledBy(call), ", which may have a lock"));
  }
  if (body != nullptr && call.getType()->isPointerType() && IsAccess(*body)) {
    return Run(body, given, std::move(s));
  }
  return std::nullopt;
}

std::vector<const FuseFunction *> Roots(const FuseProgram &program,
                                        const Askers &askers,
                                        bool called_only) {
  Uses uses;
  for (const auto &f : program.functions()) {
    AddUses(program, f->stmts, uses);
  }
  for (const clang::VarDecl *absl_nonnull table : program.variables()) {
    if (table->hasInit()) {
      Statements parts;
      parts.TraverseStmt(table->getInit());
      AddUses(program, parts.all, uses);
    }
  }
  std::vector<const FuseFunction *> roots;
  for (const auto &f : program.functions()) {
    int called = uses.called[f.get()];
    if (called == 0 || (!called_only && uses.named[f.get()] > called) ||
        !NotificationsOf(askers, f->where).empty()) {
      roots.push_back(f.get());
    }
  }
  return roots;
}

bool LeadsTo(const FuseProgram &program, const Askers &askers,
             const FuseFunction &f,
             absl::FunctionRef<bool(const FuseFunction &)> so) {
  absl::flat_hash_set<const FuseFunction *> seen = {&f};
  std::vector<const FuseFunction *> work = {&f};
  while (!work.empty()) {
    const FuseFunction &one = *work.back();
    work.pop_back();
    if (so(one)) {
      return true;
    }
    for (const Stmt *absl_nonnull s : one.stmts) {
      std::vector<const clang::FunctionDecl *> runs = CleanupsOf(*s);
      runs.push_back(CalleeOf(s));
      for (const clang::FunctionDecl *absl_nullable run : runs) {
        const FuseFunction *to = program.Ours(run);
        if (to != nullptr && NotificationsOf(askers, to->where).empty() &&
            seen.insert(to).second) {
          work.push_back(to);
        }
      }
    }
  }
  return false;
}

}  // namespace dcfs
