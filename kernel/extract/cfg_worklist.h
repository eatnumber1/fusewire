// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Shared forward finite-lattice CFG worklist and Clang CFG block helpers.
// Used by sound dataflow analyses over fs/fuse and its caller units.
#ifndef KERNEL_EXTRACT_CFG_WORKLIST_H_
#define KERNEL_EXTRACT_CFG_WORKLIST_H_

#include <optional>
#include <type_traits>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/function_ref.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Stmt.h"
#include "clang/Analysis/CFG.h"
#include "llvm/Support/Casting.h"

namespace dcfs {

// Statements of a Clang CFG block, skipping non-statement CFG elements such as
// CFGCleanupFunction from Linux `guard(...)` macros.
inline std::vector<const clang::Stmt *> StmtsOfBlock(
    const clang::CFGBlock *absl_nonnull blk) {
  std::vector<const clang::Stmt *> out;
  for (const clang::CFGElement &el : *blk) {
    if (std::optional<clang::CFGStmt> cs = el.getAs<clang::CFGStmt>()) {
      out.push_back(cs->getStmt());
    }
  }
  return out;
}

// Variable declarations in `ds`, skipping non-VarDecl declarations (such as
// local typedefs or static assertions).
inline std::vector<const clang::VarDecl *> VarDeclsOf(
    const clang::DeclStmt *absl_nonnull ds) {
  std::vector<const clang::VarDecl *> out;
  for (const clang::Decl *d : ds->decls()) {
    if (const auto *vd = llvm::dyn_cast<clang::VarDecl>(d)) {
      out.push_back(vd);
    }
  }
  return out;
}

// Replaces `dst` with the intersection of `dst` and `src` on equal values.
// Returns true if `dst` changed.
template <typename K, typename V>
bool IntersectEqualMap(absl::flat_hash_map<K, V> &dst,
                       const absl::flat_hash_map<K, V> &src) {
  bool changed = false;
  for (auto it = dst.begin(); it != dst.end();) {
    auto sit = src.find(it->first);
    if (sit == src.end() || sit->second != it->second) {
      dst.erase(it++);
      changed = true;
    } else {
      ++it;
    }
  }
  return changed;
}

// Joins `next` into `in_map[succ]` and pushes `succ` onto `work` if the state
// grew. `join(dst, src)` must be monotone and return true iff `dst` changed.
template <typename S>
void PushCfgEdge(
    const clang::CFGBlock *absl_nullable succ, const S &next,
    absl::flat_hash_map<const clang::CFGBlock *, S> &in_map,
    std::vector<const clang::CFGBlock *> &work,
    std::type_identity_t<absl::FunctionRef<bool(S &, const S &)>> join) {
  if (succ == nullptr) {
    return;
  }
  auto [it, inserted] = in_map.try_emplace(succ, next);
  if (inserted || join(it->second, next)) {
    work.push_back(succ);
  }
}

// Runs a forward fixed-point worklist over `cfg`, starting with `entry_state`
// at `cfg.getEntry()`. For each popped block, invokes `step_block(blk, state,
// push_edge)` where `push_edge(succ, out_state)` propagates `out_state` along
// an outgoing edge.
template <typename S>
void RunCfgWorklist(
    const clang::CFG &cfg, const S &entry_state,
    std::type_identity_t<absl::FunctionRef<bool(S &, const S &)>> join,
    std::type_identity_t<absl::FunctionRef<void(
        const clang::CFGBlock *absl_nonnull, S &,
        absl::FunctionRef<void(const clang::CFGBlock *absl_nullable,
                               const S &)>)>>
        step_block) {
  absl::flat_hash_map<const clang::CFGBlock *, S> in_map;
  std::vector<const clang::CFGBlock *> work;
  const clang::CFGBlock *entry = &cfg.getEntry();
  in_map.emplace(entry, entry_state);
  work.push_back(entry);
  auto push_edge = [&](const clang::CFGBlock *absl_nullable succ,
                       const S &next) {
    PushCfgEdge<S>(succ, next, in_map, work, join);
  };
  while (!work.empty()) {
    const clang::CFGBlock *blk = work.back();
    work.pop_back();
    S st = in_map.at(blk);
    step_block(blk, st, push_edge);
  }
}

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_CFG_WORKLIST_H_
