// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Runs each path through a function with the locks that the path has, for the
// rows on those that fs/fuse has (locks.h) and on those that the rest of the
// kernel has when it calls fs/fuse (caller_locks.h).
//
// A lock is called by its field and by the path that leads to it from what the
// function was given, `inode.i_rwsem of dir`, with `shared ` in front where it
// is held for reading.
#ifndef KERNEL_EXTRACT_LOCK_RUNNER_H_
#define KERNEL_EXTRACT_LOCK_RUNNER_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "kernel/extract/askers.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"
#include "kernel/extract/reply_runner.h"

namespace dcfs {

// The fields that are locks, of those that a call does not name.
inline constexpr std::string_view kSuperLock = "super_block.s_umount";
inline constexpr std::string_view kFolioLock = "folio.flags";
// What is before a lock that is held for reading.
inline constexpr std::string_view kSharedLock = "shared ";

// What a call does with a lock.
enum class Does : uint8_t {
  kTakes,
  kMayTake,
  kTries,
  kStarts,
  kGives,
  kTakesAndGives,
  kShares,
  kReturns
};

struct LockCall {
  std::string_view name;
  Does does;
  bool shared = false;
  // The field that the lock is; empty where the call is given the lock.
  std::string_view lock = {};
  // From what the call is given to the struct that has the field.
  std::string_view to = {};
};

// What a call of `name` does; null where it is no such call.
const LockCall *absl_nullable LockCallOf(std::string_view name);
// Whether what the kernel writes of a call is of bits, or of who else has what
// is locked, and so is not followed: that of a folio's lock, and of a pipe's.
bool IsOfBits(const LockCall &does);
// Whether `name` gets a folio of the cache, which it may lock.
bool GetsFolio(std::string_view name);
// Whether `type` is a pointer to a folio or a page.
bool IsFolio(clang::QualType type);

// What leads to a call that may wait for a lock by what headers have.
class Lockers {
 public:
  bool Has(const clang::FunctionDecl &f);

 private:
  absl::flat_hash_map<const clang::FunctionDecl *, bool> known_;
};

// Whether it waits on a request, for its answer.
bool WaitsForAnswer(const FuseFunction &f);
// The name of the function that `call` calls, or of the field or the variable
// that points to it; empty where neither does.
std::string CalledBy(const clang::CallExpr &call);
// Whether `call`, of what is not known to be of a lock, may be of one.
bool MayLock(const clang::CallExpr &call);

// The flag of __filemap_get_folio for a folio that is locked, FGP_LOCK
// (include/linux/pagemap.h).
inline constexpr int64_t kFgpLock = 2;

// What the log of a path has (Note): that it has the lock that is named after
// this,
inline constexpr std::string_view kHeld = "held ";
// and the lock that a guard lets go of, after this and the guard (GuardOf).
inline constexpr std::string_view kGuard = "guard ";
// What a base is where a path knows how it came to it (PathBase::field).
inline constexpr std::string_view kPath = "is ";

// Whether a call that returns no null pointer made what `base` is.
bool IsMade(const PathBase &base);
// The path that leads to `v`, or the variable that it is the address of, as
// VARIABLE@FUNCTION.
std::string PathOf(const PathState &s, const PathValue &v);
// The locks that a path has.
PathLog HeldBy(const PathState &s);
void Hold(PathState &s, std::string_view lock);
void Free(PathState &s, std::string_view lock);
// What begins a note of the lock that the guard that `made` makes has.
std::string GuardOf(const clang::Expr &made);

// The notifications that `where` is what the kernel runs for.
absl::btree_set<std::string> NotificationsOf(const Askers &askers,
                                             const std::string &where);

// Sets of locks, each held at some time, by what is done then.
using LockSets = absl::btree_map<std::string, absl::btree_set<PathLog>>;
using Functions = absl::flat_hash_set<const FuseFunction *>;
// The opcodes of the requests that a function sends by a call of another, by
// both (SiteOf).
using Sites = absl::btree_map<std::string, absl::btree_set<std::string>>;
std::string SiteOf(std::string_view where, std::string_view callee);

// What does not change from path to path.
struct LocksKnown {
  const Sites *absl_nonnull sites;
  const Functions *absl_nonnull sends_or_locks;
  const ReplyFunctions *absl_nonnull locks;
  const ReplyFunctions *absl_nonnull waiting;  // for an answer
  const Askers *absl_nonnull askers;
  Lockers *absl_nonnull lockers;
};

class LockRunner : public ReplyRunner {
 public:
  LockRunner(const LocksKnown &known, const FuseFunction &f, PathLog given)
      : ReplyRunner(*known.locks, /*reply=*/false),
        sites_(*known.sites),
        sends_or_locks_(*known.sends_or_locks),
        waiting_(*known.waiting),
        askers_(*known.askers),
        lockers_(*known.lockers),
        root_(f),
        given_(std::move(given)) {}

  // A lock that a path lets go of, and neither took nor was given.
  const std::string &lacks() const { return lacks_; }
  // What is held where each request is sent whose answer is waited for there,
  // and where each other is.
  const LockSets &waits() const { return waits_; }
  const LockSets &queues() const { return queues_; }
  // The locks that are waited for, with what is held then.
  const LockSets &takes() const { return takes_; }
  // Those that a path has taken and not let go of when it returns.
  const PathLog &leaves() const { return leaves_; }

 protected:
  PathValue Argument(PathState &s,
                     const clang::ParmVarDecl &parameter) override;
  std::optional<PathValue> Loaded(PathState &s, const PathValue &address,
                                  std::string_view name) override;
  bool MustKnowRequest() const override { return false; }
  bool RunsSender(const FuseFunction &f) const override;
  void SentUnknown(PathState &s,
                   const clang::CallExpr *absl_nonnull call) override {
    AddSent(s, *call, "");
  }
  std::optional<Outcomes> Answered(
      PathState &s, const ReplyRequest &request,
      const clang::CallExpr *absl_nonnull call,
      const std::vector<PathValue> &given) override;
  std::optional<Outcomes> Named(PathState &s, std::string_view name,
                                const clang::CallExpr *absl_nonnull call,
                                const std::vector<PathValue> &given) override;
  void Returned(PathState &s, const PathValue &returned) override;
  void Cleanup(PathState &s, const clang::VarDecl &var) override;

  // The ends of a call that gets a folio, or a `page`, with `flags`.
  virtual Outcomes GetFolio(PathState s, const PathValue &flags, bool page,
                            const std::vector<PathValue> &given);
  // The ends of a call that says what is known of what it is given.
  virtual std::optional<Outcomes> Told(PathState &s, std::string_view name,
                                       const std::vector<PathValue> &given);
  // The ends of a call of `f`, which leads to a request or a lock.
  virtual Outcomes RunOnce(PathState s, const FuseFunction &f,
                           const std::vector<PathValue> &given);
  // The ends of a call that lets go of `lock`.
  virtual Outcomes Give(PathState s, const LockCall &does,
                        const std::string &lock);

  // What is at `address`, which the path `at` leads to.
  static std::optional<PathValue> LoadedFrom(PathState &s, std::string_view at,
                                             std::string_view name);
  // The ends of a call of what is not followed.
  std::optional<Outcomes> NotFollowed(PathState &s, std::string_view name,
                                      const clang::CallExpr &call,
                                      const std::vector<PathValue> &given);
  // The end of a call that left the locks as they were.
  Outcomes Left(PathState s, const std::vector<PathValue> &given);
  // The lock of `kind` that is let go of by `name`, which is no path from what
  // the function was given.
  std::string GivenBack(const PathState &s, const LockCall &does,
                        std::string_view kind, std::string_view name);
  bool Matters(const FuseFunction &f) const {
    return sends_or_locks_.contains(&f);
  }
  void Lacks(std::string lock) { lacks_ = std::move(lock); }

 private:
  // `call` sends a request of `opcode`; empty for one that the path does not
  // know.
  void AddSent(const PathState &s, const clang::CallExpr &call,
               std::string_view opcode);
  // The opcodes of the requests that who runs now has made, and sends by
  // `callee`, whatever path came there; `?` where the rows have none.
  absl::btree_set<std::string> OpcodesAt(std::string_view callee) const;
  // The ends of a call that does `does` with the lock `lock`.
  Outcomes Take(PathState s, const LockCall &does, const std::string &lock);
  // The lock that `call`, given `given`, does `does` with; empty where it is
  // refused.
  std::string LockOf(PathState &s, const LockCall &does,
                     const clang::CallExpr &call, const PathValue &given);
  // The ends of a call that returns what `name` says, with its lock `field`
  // taken, or `none`.
  Outcomes New(PathState s, std::string_view field, std::string_view name,
               const PathValue &none);
  // The ends of a call of a function of the kernel's other than those that are
  // followed.
  std::optional<Outcomes> Outside(PathState &s, std::string_view name,
                                  const clang::CallExpr &call,
                                  const std::vector<PathValue> &given);
  // RunOnce, where it knows nothing but the names of what it is given: too much
  // rather than too little is found then.
  Outcomes RunBlind(PathState s, const FuseFunction &f,
                    const std::vector<PathValue> &given);

  const Sites &sites_;
  const Functions &sends_or_locks_;
  const ReplyFunctions &waiting_;
  const Askers &askers_;
  Lockers &lockers_;
  const FuseFunction &root_;
  PathLog given_;  // the locks it has at its start
  std::string lacks_;
  LockSets waits_;
  LockSets queues_;
  LockSets takes_;
  PathLog leaves_;
  // The calls that are not run again, by who is called, what it is given and
  // what is held.
  absl::flat_hash_set<std::string> ran_;
  // How often each function ran with each set of locks held.
  absl::flat_hash_map<std::string, int> times_;
};

// The functions of `program` that something it does not have may call: those
// that somebody has other than to call it by its name, unless `called_only`,
// those that nobody has, and the notifications.
std::vector<const FuseFunction *> Roots(const FuseProgram &program,
                                        const Askers &askers, bool called_only);

// Whether `f` leads to one that is `so`, other than through a notification:
// each of those has rows of its own.
bool LeadsTo(const FuseProgram &program, const Askers &askers,
             const FuseFunction &f,
             absl::FunctionRef<bool(const FuseFunction &)> so);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_LOCK_RUNNER_H_
