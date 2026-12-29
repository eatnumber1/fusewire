// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Runs each path through a function that has a reply of the daemon's, for who
// asks what becomes of what the reply gives the kernel: a lookup of a node
// (lookups.h), an open file (opens.h). A path keeps what it learned of the
// reply, and how the kernel writes that; and when it is done with what the
// reply gave, how. What it learned must then say why another path is not done
// with it (Unended).
// What it takes for granted is at the top of reply_runner.cc.
#ifndef KERNEL_EXTRACT_REPLY_RUNNER_H_
#define KERNEL_EXTRACT_REPLY_RUNNER_H_

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/path_runner.h"
#include "kernel/extract/path_state.h"
#include "kernel/extract/program.h"

namespace dcfs {

// A nodeid, a number of lookups and a file handle: a u64
// (include/uapi/linux/fuse.h).
inline constexpr int64_t kNumberBits = 64;

// ---- What a base is (PathBase::field) ----

// A request:
inline constexpr std::string_view kRequest = "a request";
// A pointer that is no error; what says more of it starts with this:
inline constexpr std::string_view kNoError = "no error";
// And whether it is one, where that is not known.
inline constexpr std::string_view kIsError = "whether it is an error";
// The two fields of a reply that tell what it gives, as they are loaded:
inline constexpr std::string_view kNodeid = "@fuse_entry_out.nodeid";
inline constexpr std::string_view kFh = "@fuse_open_out.fh";

// Whether `field` is of a reply that is at hand, with what is around it.
bool IsReply(std::string_view field);
// Whether it is of a value that the reply decides, alone or with others.
bool IsOfReply(std::string_view field);
// What `v` is said to be; empty for what nothing is.
std::string_view SaidOf(const PathState &s, const PathValue &v);

// ---- What a path did (PathState::copied, in order and once each) ----

using PathLog = absl::btree_set<std::string>;

PathLog LogOf(const PathState &s);
void SetLog(PathState &s, const PathLog &log);
void Note(PathState &s, std::string_view one);
// Whether the path has a reply.
bool HasReply(const PathState &s);
// Whether `one` says that the path was done with what the reply gave: it starts
// with a `+`.
bool IsEnd(std::string_view one);

// What became of one reply, or of one entry of it.
struct Fate {
  std::vector<std::string> log = {};  // PathState::copied
  bool last = false;  // the function ended, and looked at no entry after it

  auto operator<=>(const Fate &) const = default;
};

// ---- The functions ----

const clang::BinaryOperator *absl_nullable AssignmentOf(
    const clang::Stmt *absl_nonnull s);
// The field that `s` stores in, `STRUCT.FIELD`; empty when it stores in none.
std::string NameStoredIn(const clang::Stmt *absl_nonnull s);
// Whether `f` stores in `field`.
bool HasStoreOf(const FuseFunction &f, std::string_view field);
// The functions of `program` that look at the field `name`.
absl::btree_set<std::string> LookersAt(const FuseProgram &program,
                                       std::string_view name);
// The struct of a reply that `s` says is to be stored somewhere, by its name;
// empty when it says no such thing.
std::string_view AskedBy(const clang::Stmt *absl_nonnull s);

// What is known of every function of a kernel.
class ReplyFunctions {
 public:
  // `matters` says of a function that what it does itself is to be followed.
  // `requests` are the rows of the kernel's requests, `opcodes` its opcodes.
  ReplyFunctions(const FuseProgram &program,
                 std::span<const std::string> requests,
                 std::span<const Opcode> opcodes,
                 absl::FunctionRef<bool(const FuseFunction &)> matters);

  const FuseProgram &program() const { return program_; }
  // Whether `name` sends the request that it is given.
  bool Sends(std::string_view name) const { return sends_.contains(name); }
  // The name of `opcode`; empty for what is none.
  std::string_view OpcodeOf(const PathValue &opcode) const;
  // Whether a call of `f` may do what is to be followed.
  bool Matters(const FuseFunction &f) const { return matters_.contains(&f); }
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

  // The functions that `is` holds for.
  Functions Those(absl::FunctionRef<bool(const FuseFunction &)> is) const;
  Functions LeadingTo(const Functions &to) const;

  const FuseProgram &program_;
  absl::flat_hash_map<int64_t, std::string> opcodes_;
  absl::flat_hash_set<std::string> sends_;
  absl::flat_hash_set<std::string> stored_;
  bool stores_connection_ = false;
  Functions matters_;
  Functions fills_;
  Functions straight_;
  Functions pure_;
};

// ---- The paths ----

// The struct that `lvalue` is a field of, where it is one, and where that is,
// `lvalue` being at `address`.
const clang::RecordDecl *absl_nullable StructOf(
    const clang::Expr *absl_nonnull lvalue);
PathValue StructAt(PathValue address, const clang::Expr *absl_nonnull lvalue);

// What the field `name` of the struct at `at`, a `record`, has; kAny where that
// is not known.
PathValue HeldIn(const PathState &s, const PathValue &at,
                 const clang::RecordDecl *absl_nullable record,
                 std::string_view name);

// A request that is sent, or is to be.
struct ReplyRequest {
  PathValue at = {};
  const clang::RecordDecl *absl_nullable args = nullptr;  // struct fuse_args

  // What its field `name` has; 0 for one that the kernel lacks.
  PathValue Held(const PathState &s, std::string_view name) const;
  // The first `bits` bits of its first argument.
  PathValue Argument(const PathState &s, int64_t bits) const;
};

class ReplyRunner : public PathRunner {
 public:
  // Runs `f`, and finds the fate of each reply that it has.
  void Follow(const FuseFunction &f);

  const std::string &why() const { return why_; }
  const absl::btree_set<Fate> &fates() const { return fates_; }
  // When a path is not done with what a reply gave, as `; none if COND` for
  // each way. Nothing where one learned no such COND, which no path has that is
  // done: `why` is then what it learned.
  std::optional<std::string> Unended(std::string &why) const;
  // The ends that paths came to, without their `+`.
  PathLog Ends() const;

 protected:
  using State = PathState;
  using Val = PathValue;

  // Where not `reply`, what is run has no reply, and starts as if it had one.
  ReplyRunner(const ReplyFunctions &known, bool reply);

  // What who runs it knows more than this does:
  // `address`, in memory of which nothing is held, as it is loaded by `name`.
  virtual std::optional<Val> Loaded(State & /*s*/, const Val & /*address*/,
                                    std::string_view /*name*/) {
    return std::nullopt;
  }
  // `v` is about to be stored in `lvalue`, which is `name`; whether that store
  // is of no more use.
  virtual bool Stored(State & /*s*/, const Val & /*address*/, const Val & /*v*/,
                      const clang::Expr *absl_nonnull /*lvalue*/,
                      std::string_view /*name*/) {
    return false;
  }
  // Whether the request that is sent now is followed: then it is refused where
  // it is not known.
  virtual bool MustKnowRequest() const { return true; }
  // Whether `f`, which sends a request by a call of another that does, is run
  // rather than taken for the call that sends it.
  virtual bool RunsSender(const FuseFunction & /*f*/) const { return false; }
  // `call` sends a request that is not known, where that is not refused.
  virtual void SentUnknown(State & /*s*/,
                           const clang::CallExpr *absl_nonnull /*call*/) {}
  // `request` is sent.
  virtual void Sent(State & /*s*/, const ReplyRequest & /*request*/) {}
  // The answers of `request`, sent by `call`, which is given `given`, where who
  // runs it does not follow what is in a reply.
  virtual std::optional<Outcomes> Answered(
      State & /*s*/, const ReplyRequest & /*request*/,
      const clang::CallExpr *absl_nonnull /*call*/,
      const std::vector<Val> & /*given*/) {
    return std::nullopt;
  }
  // The ends of `call`, of `name`, which is given `given`.
  virtual std::optional<Outcomes> Named(
      State & /*s*/, std::string_view /*name*/,
      const clang::CallExpr *absl_nonnull /*call*/,
      const std::vector<Val> & /*given*/) {
    return std::nullopt;
  }
  // Whether nobody who is not followed stores in what `field` is said of.
  virtual bool Stays(std::string_view field) const;
  // What the function that is run first is given for `parameter`.
  virtual Val Argument(State &s, const clang::ParmVarDecl &parameter);
  // The function that is run first returns `returned`.
  virtual void Returned(State & /*s*/, const Val & /*returned*/) {}
  // Another reply is looked at from here on: the structs in it, each by the
  // base that it is in.
  virtual void Begin(State &s,
                     const absl::btree_map<int, std::string> &structs);

  void Refuse(std::string_view why) override;
  bool Refused() const override { return !why_.empty(); }
  std::optional<Val> Ordered(State &s,
                             const clang::BinaryOperator *absl_nonnull e,
                             const Val &left, const Val &right) override;
  Val Computed(State &s, const clang::BinaryOperator *absl_nonnull e,
               const Val &v, const Val &left, const Val &right) override;
  void Learned(State &s, const Val &v, bool nonzero) override;

  std::string WhereOf(
      const clang::FunctionDecl *absl_nonnull f) const override {
    return std::string(NameOf(f));
  }
  Val Load(State &s, const Val &address,
           const clang::Expr *absl_nonnull lvalue) override;
  void Store(State &s, const Val &address, Val v,
             const clang::Expr *absl_nonnull lvalue) override;
  Outcomes Call(State s, const clang::CallExpr *absl_nonnull e) override;
  void Assembly(State &s, const std::vector<Val> &given) override {
    GiveOthers(s, given);
  }
  void Cleanup(State &s, const clang::VarDecl & /*var*/) override {
    GiveOthers(s, {});
  }
  void Assigning(State &s, const clang::BinaryOperator *absl_nonnull e,
                 const Val &v) override;
  Val Narrowed(State &s, const Val &v, const clang::Expr &from) override;

  // Others have `given`, and may do with memory what they like.
  void GiveOthers(State &s, const std::vector<Val> &given) const;
  // A path is about to know no longer what `base` has: a call may change it.
  virtual void Losing(State & /*s*/, int /*base*/) const {}
  // The path is done with what the reply gave, as `what` says. `twice` is why
  // it is refused when it already was.
  void Ended(State &s, std::string_view what, std::string_view twice);
  static Outcomes One(State s, Val returned);

  const ReplyFunctions &known() const { return known_; }
  bool reply() const { return reply_; }

 private:
  Val LoadReply(State &s, const Val &address,
                const clang::Expr *absl_nonnull lvalue);
  // `e` is one way that the kernel writes what `key` names.
  void Say(const std::string &key, const clang::Expr *absl_nonnull e);
  // How the kernel writes what a path learned, or all of it.
  std::string TextOf(std::string_view learned) const;
  std::string TextOfAll(const PathLog &learned, std::string_view between) const;
  // What `e` is, which `of`, a call or an operation, makes of `given`.
  Val Made(State &s, std::string_view of, const std::vector<Val> &given,
           const clang::Expr *absl_nonnull e, bool same_again);
  Val MadeOf(State &s, std::string key, const clang::Expr *absl_nonnull e);
  void Settle(const State &s, bool last);
  // The end of a call of one of the functions that every runner knows.
  std::optional<Val> Common(State &s, std::string_view name,
                            const std::vector<Val> &given) const;
  Outcomes Send(State s, const clang::CallExpr *absl_nonnull e,
                const std::vector<Val> &given);
  // Of a call of `f`, a function of the program.
  Outcomes CallOurs(State s, const clang::CallExpr *absl_nonnull e,
                    const FuseFunction &f, const std::vector<Val> &given);

  const ReplyFunctions &known_;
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

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_REPLY_RUNNER_H_
