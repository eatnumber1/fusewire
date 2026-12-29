// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Runs each path through a function on abstract values (path_state.h), with
// the functions it calls where who runs it says so. A loop is run until nothing
// new holds at its top. What a load, a store and a call come to is the
// runner's to say.
#ifndef KERNEL_EXTRACT_PATH_RUNNER_H_
#define KERNEL_EXTRACT_PATH_RUNNER_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/path_state.h"

namespace dcfs {

// What `address`, in a variable at file scope, has.
PathValue LoadStatic(const PathValue &address);

class PathRunner {
 public:
  PathRunner(const PathRunner &) = delete;
  PathRunner(PathRunner &&) = delete;
  PathRunner &operator=(const PathRunner &) = delete;
  PathRunner &operator=(PathRunner &&) = delete;
  virtual ~PathRunner();

 protected:
  // The end of a path through an expression or a function.
  struct Outcome {
    PathState state;
    PathValue returned = {};
  };
  using Outcomes = std::vector<Outcome>;

  // Where `counts`, a number that is known stays so when it is added to: only
  // for who knows how often each loop is run.
  PathRunner(int max_steps, bool counts)
      : max_steps_(max_steps), counts_(counts) {}

  // The function that runs.
  const clang::ASTContext &Context() const {
    return running_.back()->getASTContext();
  }

  // Why it cannot be followed; no more is run once it was.
  virtual void Refuse(std::string_view why) = 0;
  virtual bool Refused() const = 0;
  virtual std::string WhereOf(
      const clang::FunctionDecl *absl_nonnull f) const = 0;

  // `lvalue`, which is at `address`.
  virtual PathValue Load(PathState &s, const PathValue &address,
                         const clang::Expr *absl_nonnull lvalue) = 0;
  // Stores `v` in `lvalue`, which is at `address`.
  virtual void Store(PathState &s, const PathValue &address, PathValue v,
                     const clang::Expr *absl_nonnull lvalue) = 0;
  virtual Outcomes Call(PathState s, const clang::CallExpr *absl_nonnull e) = 0;
  // Assembly that is given `given`.
  virtual void Assembly(PathState &s, const std::vector<PathValue> &given) = 0;
  // The same, of `assembly`: `given` is its operands in order, an output by its
  // address.
  virtual void AssemblyOf(PathState &s, const clang::AsmStmt & /*assembly*/,
                          const std::vector<PathValue> &given) {
    Assembly(s, given);
  }
  // A variable's cleanup function runs.
  virtual void Cleanup(PathState &s, const clang::VarDecl &var) = 0;
  // `s` comes to a block for the `times`th time in one run of its function. Who
  // runs it may forget what it knows, so that states that differ in it are one.
  virtual void Arrived(PathState & /*s*/, int /*times*/) {}
  // `e` is about to store `v`.
  virtual void Assigning(PathState & /*s*/,
                         const clang::BinaryOperator *absl_nonnull /*e*/,
                         const PathValue & /*v*/) {}
  // An initialiser put `v` in `cell`, `name` of a struct.
  virtual void Initialised(PathState & /*s*/, PathCell /*cell*/,
                           const PathValue & /*v*/,
                           const std::string & /*name*/) {}
  // What `left` and `right` come to by `op`, an addition or a subtraction of
  // numbers or of bytes, for who knows more of it than numbers; nothing where
  // that is no more.
  virtual std::optional<PathValue> Added(PathState & /*s*/,
                                         clang::BinaryOperatorKind /*op*/,
                                         const PathValue & /*left*/,
                                         const PathValue & /*right*/) {
    return std::nullopt;
  }
  // What is left of `v`, a number that is not known, in a type with fewer bits.
  virtual PathValue Narrowed(PathState & /*s*/, const PathValue & /*v*/,
                             const clang::Expr & /*from*/) {
    return {};
  }
  // As Added, of an order between numbers that are not both known.
  virtual std::optional<PathValue> Ordered(
      PathState & /*s*/, const clang::BinaryOperator *absl_nonnull /*e*/,
      const PathValue & /*left*/, const PathValue & /*right*/) {
    return std::nullopt;
  }
  // What `e`, an operation on `left` and `right` that stores nothing, comes to,
  // where `v` is what is known of it here.
  virtual PathValue Computed(PathState & /*s*/,
                             const clang::BinaryOperator *absl_nonnull /*e*/,
                             const PathValue &v, const PathValue & /*left*/,
                             const PathValue & /*right*/) {
    return v;
  }
  // The same of `e`, which stores what it comes to, as `left |= right` does.
  virtual PathValue Changed(PathState & /*s*/,
                            const clang::BinaryOperator *absl_nonnull /*e*/,
                            const PathValue &v, const PathValue & /*left*/,
                            const PathValue & /*right*/) {
    return v;
  }
  // A path goes on where `v` is not 0, or is.
  virtual void Learned(PathState & /*s*/, const PathValue & /*v*/,
                       bool /*nonzero*/) {}
  // `v` goes where it is not followed.
  virtual void Escape(const PathValue & /*v*/) {}

  // Runs `f`.
  Outcomes Run(const clang::FunctionDecl *absl_nonnull f,
               const std::vector<PathValue> &arguments, PathState s);

  // The function that was called first, and those it calls.
  std::vector<const clang::FunctionDecl *> running_;
  int steps_ = 0;

 private:
  std::vector<std::pair<PathState, const clang::CFGBlock *>> After(
      PathState s, const clang::CFGBlock &block, const PathBody &body);
  std::vector<PathState> RunBlock(PathState s, const clang::CFGBlock &block,
                                  const PathBody &body);
  std::vector<PathState> StepOne(PathState s,
                                 const clang::Stmt *absl_nonnull stmt,
                                 const PathBody &body);
  std::vector<PathState> StepExpression(PathState s,
                                        const clang::Expr *absl_nonnull e,
                                        const PathBody &body);
  void StepAssembly(PathState &s, const clang::AsmStmt *absl_nonnull assembly);

  PathValue Evaluate(PathState &s, const clang::Expr *absl_nonnull e);
  PathValue EvaluateOne(PathState &s, const clang::Expr *absl_nonnull e);
  PathValue EvaluateOther(PathState &s, const clang::Expr *absl_nonnull e);
  PathValue Element(PathState &s,
                    const clang::ArraySubscriptExpr *absl_nonnull e);
  PathValue Unary(PathState &s, const clang::UnaryOperator *absl_nonnull e);
  PathValue Step(PathState &s, const clang::UnaryOperator *absl_nonnull e,
                 const PathValue &address);
  PathValue Sum(PathValue left, const PathValue &right,
                clang::QualType type) const;
  std::optional<int64_t> NumberOf(const PathValue &v,
                                  const clang::Expr *absl_nonnull e) const;
  PathValue AssignMore(PathState &s,
                       const clang::BinaryOperator *absl_nonnull e,
                       const PathValue &address, const PathValue &more);
  PathValue Past(const clang::BinaryOperator *absl_nonnull e, PathValue left,
                 const PathValue &right) const;
  std::optional<PathValue> Additive(PathState &s,
                                    const clang::BinaryOperator *absl_nonnull e,
                                    const PathValue &left,
                                    const PathValue &right);
  PathValue Binary(PathState &s, const clang::BinaryOperator *absl_nonnull e);
  static PathValue Logical(const PathState &s,
                           const clang::BinaryOperator *absl_nonnull e,
                           const PathValue &right);
  PathValue Operation(PathState &s, const clang::BinaryOperator *absl_nonnull e,
                      const PathValue &left, const PathValue &right);
  PathValue Assign(PathState &s, const clang::BinaryOperator *absl_nonnull e);
  PathValue Cast(PathState &s, const clang::CastExpr *absl_nonnull e);
  void Declare(PathState &s, const clang::VarDecl *absl_nonnull var);
  void Initialise(PathState &s, PathCell to, const clang::Expr *absl_nonnull e);
  void InitialiseField(PathState &s, PathCell record,
                       const clang::FieldDecl *absl_nonnull field,
                       const clang::Expr *absl_nonnull e);

  absl::flat_hash_map<const clang::FunctionDecl *, std::unique_ptr<PathBody>>
      bodies_;
  int max_steps_;
  bool counts_;
};

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_PATH_RUNNER_H_
