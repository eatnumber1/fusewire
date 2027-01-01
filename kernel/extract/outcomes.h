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
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/Analysis/Analyses/Dominators.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"

namespace dcfs {

// What the paths from somewhere come to.
struct Outcome {
  // The constants they return.
  absl::btree_set<int64_t> returns = {};
  // Whether one may return something else, or nothing.
  bool goes_on = false;
  // What each of them does to refuse an answer but return: that the inode is
  // bad, that the connection has an error or is aborted, or what a function
  // that ends a request is given.
  absl::btree_set<std::string> marks = {};

  bool operator==(const Outcome &other) const = default;
  // Whether each path returns an error, or refuses otherwise.
  bool Refuses() const;
};

class AllPaths;

// The paths of one function, and what each comes to.
class Paths {
 public:
  // `all` has those of the functions that `f` calls.
  Paths(const FuseFunction &f, const ErrorNames &errors, const AllPaths &all);

  const ErrorNames &errors() const { return errors_; }

  // What every path comes to that goes from the condition of `branch`, an `if`
  // or a `?:`, as it is `holds`; none where no path does.
  std::optional<Outcome> After(const clang::Stmt &branch, bool holds) const;

  // A way on from a `switch`: a case, or null for what no case is; and what the
  // paths that go it come to.
  struct Way {
    const clang::CaseStmt *absl_nullable of = nullptr;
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

  // What each path did to refuse an answer that its caller has too, of those
  // that may return what is not 0 when it `holds`, or 0 when it does not; of
  // all for none.
  absl::btree_set<std::string> MarksWhere(std::optional<bool> holds) const;

 private:
  // The constants that a value may be; empty where it may be anything.
  using Numbers = absl::btree_set<int64_t>;
  // What is known where a path is: the values of the variables, which side of
  // each `?:` it took last, and what it did of Outcome::marks.
  struct State {
    absl::flat_hash_map<const clang::VarDecl *, Numbers> values = {};
    absl::flat_hash_map<const clang::Stmt *, bool> taken = {};
    absl::btree_set<std::string> marks = {};

    bool operator==(const State &other) const = default;
  };
  struct End {
    Numbers values = {};
    absl::btree_set<std::string> marks = {};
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
  void Store(const clang::VarDecl *absl_nullable var,
             const clang::Expr *absl_nonnull value, State &state) const;
  void Assign(const clang::BinaryOperator &assign, State &state) const;
  void Declare(const clang::DeclStmt &declared, State &state) const;
  void Call(const clang::CallExpr &call, State &state) const;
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
  // Clang builds one for every function of C it can read (CFG.cpp, badCFG).
  absl_nonnull std::unique_ptr<clang::CFG> cfg_;
  // Works each block out when it is asked first.
  mutable clang::ControlDependencyCalculator depends_;
  // The block that has each statement.
  absl::flat_hash_map<const clang::Stmt *, clang::CFGBlock *> blocks_;
  // The variables that something but an assignment may change.
  absl::flat_hash_set<const clang::VarDecl *> changed_;
  Run whole_;
};

// The paths of each function of a kernel, made when they are asked for.
class AllPaths {
 public:
  AllPaths(const FuseProgram &program, const ErrorNames &errors)
      : program_(program), errors_(errors) {}
  ~AllPaths() = default;
  // Each Paths has a reference to it.
  AllPaths(const AllPaths &) = delete;
  AllPaths &operator=(const AllPaths &) = delete;
  AllPaths(AllPaths &&) = delete;
  AllPaths &operator=(AllPaths &&) = delete;

  const Paths &Of(const FuseFunction &f);

  // Paths::MarksWhere of `callee`; empty for a function outside fs/fuse, and
  // for one that is not made yet, as it calls itself.
  absl::btree_set<std::string> MarksWhere(
      const clang::FunctionDecl *absl_nullable callee,
      std::optional<bool> holds) const;

 private:
  const FuseProgram &program_;
  const ErrorNames &errors_;
  // Null for one that is waiting for those it calls.
  absl::flat_hash_map<const FuseFunction *, std::unique_ptr<Paths>> made_;
};

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_OUTCOMES_H_
