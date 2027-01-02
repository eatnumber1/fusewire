// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which way a copy state (fuse_copy_state) copies: out, from the kernel to the
// daemon, or in. fuse_copy_one goes either way, by the state's `write`.
#ifndef KERNEL_EXTRACT_COPY_WAYS_H_
#define KERNEL_EXTRACT_COPY_WAYS_H_

#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/program.h"

namespace dcfs {

inline constexpr std::string_view kCopyState = "fuse_copy_state";

// `e` past what only makes it an address, or what is there, or another type.
const clang::Expr *absl_nonnull Bare(const clang::Expr *absl_nonnull e);
// The variable `e` is, or is the address of; null when it is a part of one.
const clang::VarDecl *absl_nullable VariableOf(
    const clang::Expr *absl_nonnull e);

// The values a local variable is given in its function; and whether they are
// all of what it may have.
struct Values {
  std::vector<const clang::Expr *> of = {};
  bool whole = true;
};

// Those of `var` in `f`. An address of it that is one of `known` changes
// nothing.
Values GivenIn(const FuseFunction &f, const clang::VarDecl *absl_nonnull var,
               const absl::flat_hash_set<const clang::Expr *> &known);

class CopyWays {
 public:
  // The ways, as a set.
  static constexpr unsigned kIn = 1;
  static constexpr unsigned kOut = 2;

  explicit CopyWays(const FuseProgram &program);

  // The ways of the state that `state`, an argument of a call in `f`, leads to:
  // what its function's callers give, for a parameter, and what the function
  // and those it calls make of it. It is kOut alone only where each place that
  // makes one first has a function store that, and nobody may change it after.
  // Either, for one that is read from memory, has an initialiser, or is not
  // made anywhere; none for a parameter of a function that only calls itself.
  unsigned Of(const clang::Expr *absl_nonnull state,
              const FuseFunction &f) const;

  // Whether the address of `f` is taken somewhere.
  bool IsTaken(const FuseFunction &f) const {
    return taken_.contains(f.decl->getName().str());
  }
  // Whether each call of `f` is seen, and there is one.
  bool CalledPlainly(const FuseFunction &f) const {
    return !IsTaken(f) && calls_.contains(&f);
  }

 private:
  struct Frame;
  struct Place;
  struct Setting;

  void CollectCalls(const FuseFunction &f);
  void CollectTaken(const std::vector<const clang::Stmt *> &stmts);
  static Place GivenBy(Place at);
  static std::optional<bool> IsSet(Place at);
  static unsigned WayStored(const clang::BinaryOperator &assign,
                            const Setting &setting);
  unsigned WaysGiven(const clang::CallExpr &call, const Setting &setting,
                     std::deque<Frame> &frames,
                     std::vector<Setting> &work) const;
  unsigned WaysHere(const Setting &setting, std::deque<Frame> &frames,
                    std::vector<Setting> &work) const;
  unsigned WaysSet(const FuseFunction &f,
                   const clang::VarDecl *absl_nonnull state) const;
  bool IsSetFirst(const FuseFunction &f,
                  const clang::VarDecl *absl_nonnull state) const;
  bool SettleWay(const FuseFunction &f,
                 const clang::ParmVarDecl *absl_nonnull p);
  void SettleWays();

  const FuseProgram &program_;
  // Each call of each function, with the function that makes it; and those
  // whose address is taken somewhere.
  absl::flat_hash_map<
      const FuseFunction *,
      std::vector<std::pair<const clang::CallExpr *, const FuseFunction *>>>
      calls_;
  absl::btree_set<std::string> taken_;
  // The ways of the state a parameter leads to.
  absl::flat_hash_map<const clang::VarDecl *, unsigned> ways_;
};

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_COPY_WAYS_H_
