// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a function of fs/fuse comes to on each side of a condition: the
// constants it returns, and what it does that refuses an answer without
// returning anything (replies.h).
#ifndef KERNEL_EXTRACT_OUTCOMES_H_
#define KERNEL_EXTRACT_OUTCOMES_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/types/optional_ref.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/Analysis/Analyses/Dominators.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"

namespace dcfs {

// What a path does to refuse an answer but return.
struct Mark {
  enum class Kind : uint8_t {
    kBadInode,
    kConnectionFailed,
    kConnectionAborted,
    kGivesAnError,  // to a function that ends a request
    kByPointer,     // or not: nobody says which of many functions it calls
  };
  Kind kind;
  // The inode, as a row names it, or who is given which error, or the pointer.
  std::string of = {};
  // Which of its function's parameters the inode is, if one.
  std::optional<unsigned> parameter = {};

  auto operator<=>(const Mark &other) const = default;
  // `the connection is aborted`, or that it `may be`.
  std::string Text(bool may) const;
};
using Marks = absl::btree_set<Mark>;

// What the paths from somewhere come to.
struct Outcome {
  // The constants they return.
  absl::btree_set<int64_t> returns = {};
  // Whether one may return something else, or nothing.
  bool goes_on = false;
  // What each of them does to refuse an answer but return, and what one may do
  // that another does not.
  Marks marks = {};
  Marks may = {};

  bool operator==(const Outcome &other) const = default;
  // Whether each path returns an error, or refuses otherwise.
  bool Refuses() const;
  // The same, or whether one may.
  bool MayRefuse() const { return !may.empty() || Refuses(); }
};

// What a condition asks of a number: whether `op` holds of it and `than`, and
// that it does, or not.
struct Asked {
  clang::BinaryOperatorKind op = clang::BO_NE;
  int64_t than = 0;
  bool holds = true;

  bool Admits(int64_t value) const;
};

class AllPaths;

// The block after `block` by its `edge`; null where no path goes there. A
// `switch` over an enum with a case for each name goes to its `default` too:
// Clang says not, but the daemon may write another number.
const clang::CFGBlock *absl_nullable NextOf(const clang::CFGBlock &block,
                                            unsigned edge);

// The blocks of `f`, which has a body, each of its expressions a step.
absl_nonnull std::unique_ptr<clang::CFG> CfgOf(const clang::FunctionDecl &f);

// The paths of one function, and what each comes to.
class Paths {
 public:
  // `all` has those of the functions that `f` calls.
  Paths(const FuseFunction &f, const ErrorNames &errors, const AllPaths &all);

  const ErrorNames &errors() const { return errors_; }

  // What every path comes to that goes from the condition of `branch`, an `if`
  // or a `?:`, as it is `holds`; none where no path does.
  std::optional<Outcome> After(const clang::Stmt &branch, bool holds) const;
  // The calls that one of them may come to, about in the order of the source;
  // one that it may come to again is there twice.
  std::vector<const clang::CallExpr *> CallsAfter(const clang::Stmt &branch,
                                                  bool holds) const;

  // A way on from a `switch`: a case, or null for what no case is; its edge, as
  // NextOf has it; and what the paths that go it come to.
  struct Way {
    const clang::CaseStmt *absl_nullable of = nullptr;
    unsigned edge = 0;
    Outcome outcome = {};
  };
  std::vector<Way> AfterEach(const clang::SwitchStmt &choice) const;

  // The conditions that decide whether `s`, a statement of the function, is
  // run, each a part of one that is written with && or ||: but those that say
  // only that the function did not refuse before it came there.
  std::vector<const clang::Expr *> Deciding(
      const clang::Stmt *absl_nonnull s) const;
  // The same, with those that say that.
  std::vector<const clang::Expr *> DecidingAll(
      const clang::Stmt *absl_nonnull s) const;

  // A condition, and whether it holds.
  struct Side {
    const clang::Expr *absl_nonnull condition;
    bool holds;
  };
  // What decides at once whether `branch`, which asks for `asks`, is run, but
  // for what its own parts say: of the conditions of Deciding, those that each
  // path that comes there was asked, with the same answer. After is not none
  // for `branch`. When `past` is true, a condition whose other side refuses is
  // kept too: it still says that `branch` is of this answer.
  std::vector<Side> Around(const clang::Stmt *absl_nonnull branch,
                           const clang::Expr *absl_nonnull asks,
                           bool past = false) const;

  // What `s`, one step of the function, or what it calls, may do to refuse an
  // answer but return.
  Marks MayDo(const clang::Stmt &s) const;

  // What each path did, and what one may have done, to refuse an answer that
  // its caller has too: of those that may return what `asked` admits, or of
  // all for none.
  Outcome MarksWhere(absl::optional_ref<const Asked> asked) const;

 private:
  // The constants that a value may be; empty where it may be anything.
  using Numbers = absl::btree_set<int64_t>;
  // What is known where a path is: the values of the variables, which side of
  // each `?:` it took last, and what it did of Outcome::marks.
  struct State {
    absl::flat_hash_map<const clang::VarDecl *, Numbers> values = {};
    // The call whose result a variable has.
    absl::flat_hash_map<const clang::VarDecl *, const clang::CallExpr *>
        results = {};
    absl::flat_hash_map<const clang::Stmt *, bool> taken = {};
    Marks marks = {};
    // What it may have done: by the last run of a call, which a condition on
    // the result may still tell, and by anything before that, at null.
    absl::flat_hash_map<const clang::CallExpr *, Marks> may = {};

    bool operator==(const State &other) const = default;
  };
  struct End {
    Numbers values = {};
    Marks marks = {};
    Marks may = {};
  };
  // What is known at the start of each block a run reaches, and its ends.
  struct Run {
    absl::flat_hash_map<const clang::CFGBlock *, State> in = {};
    std::vector<End> ends = {};
  };

  static State Join(const State &a, const State &b);
  static Numbers Either(const Numbers &a, const Numbers &b);
  static std::optional<bool> TruthOf(const Numbers &numbers);
  Numbers LogicalValue(const clang::BinaryOperator &both,
                       const State &state) const;
  Numbers SimpleValue(const clang::Expr *absl_nonnull e,
                      const State &state) const;
  std::vector<Numbers> ValuesOf(const clang::Expr *absl_nonnull e,
                                const State &state) const;
  Numbers ValueOf(const clang::Expr *absl_nonnull e, const State &state) const;
  bool IsTracked(const clang::VarDecl *absl_nullable var) const {
    return var != nullptr && var->hasLocalStorage() && !changed_.contains(var);
  }
  void NoteChange(const clang::Stmt *absl_nonnull s);
  void Store(const clang::VarDecl *absl_nullable var,
             const clang::Expr *absl_nonnull value, State &state) const;
  void Assign(const clang::BinaryOperator &assign, State &state) const;
  void Declare(const clang::DeclStmt &declared, State &state) const;
  Mark BadInode(const clang::Expr *absl_nonnull inode) const;
  Outcome MarksOf(const clang::CallExpr &call,
                  absl::optional_ref<const Asked> asked) const;
  void Call(const clang::CallExpr &call, State &state) const;
  static End EndAt(Numbers values, const State &state);
  void Ask(const clang::CFGBlock &block, bool holds, State &state) const;
  void Step(const clang::Stmt *absl_nonnull s, State &state,
            std::vector<End> &ends) const;
  bool MayGo(const clang::CFGBlock &from, unsigned edge,
             const State &state) const;
  State Through(const clang::CFGBlock &block, State state,
                std::vector<End> &ends) const;
  std::optional<State> Along(const clang::CFGBlock &block, unsigned edge,
                             State at) const;
  void Follow(const clang::CFGBlock &block, const State &at, Run &run,
              std::vector<const clang::CFGBlock *> &work) const;
  Run RunFrom(const clang::CFGBlock &start, State state) const;
  std::optional<State> Into(const clang::CFGBlock &target,
                            const clang::CFGBlock &block,
                            const State &in) const;
  std::optional<State> StateAt(const clang::CFGBlock &target,
                               const clang::Stmt &branch) const;
  // The paths of After.
  std::optional<Run> RunAfter(const clang::Stmt &branch, bool holds) const;
  static Outcome OutcomeOf(const std::vector<End> &ends);
  std::optional<Outcome> OutcomeFrom(const clang::CFGBlock &start,
                                     std::optional<State> state) const;
  std::optional<Outcome> AfterEdge(const clang::CFGBlock &block,
                                   unsigned edge) const;
  // The blocks whose conditions decide whether `block` is reached.
  std::vector<clang::CFGBlock *> Decide(
      clang::CFGBlock *absl_nonnull block) const;
  bool IsPast(const clang::CFGBlock &block, const clang::CFGBlock &to) const;

  const ErrorNames &errors_;
  const AllPaths &all_;
  const clang::ASTContext &context_;
  bool returns_nothing_;
  // What it runs only when the program was killed: no abort there refuses.
  absl::flat_hash_set<const clang::Stmt *> killed_;
  // Clang builds one for every function of C it can read (CFG.cpp, badCFG).
  absl_nonnull std::unique_ptr<clang::CFG> cfg_;
  // Works each block out when it is asked first.
  mutable clang::ControlDependencyCalculator depends_;
  // The block that has each statement.
  absl::flat_hash_map<const clang::Stmt *, clang::CFGBlock *> blocks_;
  // The variables that something but an assignment may change.
  absl::flat_hash_set<const clang::VarDecl *> changed_;
  // Those that an assignment does.
  absl::flat_hash_set<const clang::VarDecl *> assigned_;
  Run whole_;
};

// The functions that refuse an answer in one way, each FILE:FUNC.
struct Refusers {
  absl::btree_set<std::string> refuse = {};
  // Whether the way is a call by a pointer, and the functions that it may call
  // and that refuse nothing.
  bool is_by_pointer = false;
  absl::btree_set<std::string> do_not = {};
};

// The paths of each function of a kernel, made when they are asked for.
class AllPaths {
 public:
  AllPaths(const FuseProgram &program, const ErrorNames &errors);
  ~AllPaths() = default;
  // Each Paths has a reference to it.
  AllPaths(const AllPaths &) = delete;
  AllPaths &operator=(const AllPaths &) = delete;
  AllPaths(AllPaths &&) = delete;
  AllPaths &operator=(AllPaths &&) = delete;

  const Paths &Of(const FuseFunction &f);

  // Paths::MarksWhere of `callee`; empty for a function outside fs/fuse. One
  // that is not made yet, as it leads to itself, may do all that it leads to.
  Outcome MarksWhere(const clang::FunctionDecl *absl_nullable callee,
                     absl::optional_ref<const Asked> asked) const;
  // What a call by a pointer, `called`, may do: what the functions of its type
  // lead to that fs/fuse has the address of, when those are few; else only that
  // it may do something, where one of them may.
  Marks MayByPointer(const clang::Expr &called) const;

  // Who refuses, by the words of Mark::Text that say that somebody may, but for
  // whose inode or connection it is. An abort that only who was killed comes to
  // is there too. Of a pointer to too many, a function that only calls by the
  // same one again refuses nothing of its own.
  absl::btree_map<std::string, Refusers> WhoRefuses() const;

 private:
  using Functions = absl::flat_hash_set<const FuseFunction *>;
  // Adds to `pointed_` what `stmts` have the address of.
  void AddPointed(const std::vector<const clang::Stmt *> &stmts);
  // Those that `called` may call; null for none of fs/fuse's.
  const Functions *absl_nullable PointedBy(const clang::Expr &called) const;
  // `from` and what they lead to, also by a pointer that may be to `most`
  // functions.
  Functions LedToBy(const Functions &from, size_t most) const;
  // What a call of too many to follow may do, as MayByPointer.
  Marks MayByMany(const clang::Expr &called) const;
  // What these may do.
  Marks LedTo(const Functions &from) const;
  // Whether `one`, which a pointer of `type` is to, may refuse.
  bool Refuses(const FuseFunction *absl_nonnull one,
               std::string_view type) const;
  Refusers WhoRefusesBy(const std::string &type) const;

  const FuseProgram &program_;
  const ErrorNames &errors_;
  // The functions that fs/fuse has the address of, by their type: a type of
  // one unit is not that of another.
  absl::flat_hash_map<std::string, Functions> pointed_;
  // The types of too many of them to follow, one of which may refuse.
  absl::flat_hash_set<std::string> many_refuse_;
  // Null for one that is waiting for those it calls.
  absl::flat_hash_map<const FuseFunction *, std::unique_ptr<Paths>> made_;
};

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_OUTCOMES_H_
