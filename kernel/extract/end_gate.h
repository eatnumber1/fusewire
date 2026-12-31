// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What end_runner.h needs of all of fs/fuse, whatever path runs: that no code
// changes a fuse_args or a fuse_req by a form that no path shows
// (syntax_gate.h), and that `end` and `flags` are used in few ways alone.
#ifndef KERNEL_EXTRACT_END_GATE_H_
#define KERNEL_EXTRACT_END_GATE_H_

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "absl/container/btree_set.h"
#include "clang/AST/ASTContext.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"

namespace dcfs {

// The bits of the masks of EndTypes.
inline constexpr unsigned kEndArgsBit = 0;
inline constexpr unsigned kEndRequestBit = 1;

// The types that are, or lead to, a fuse_args or a fuse_req.
TrackedTypes EndTypes(std::span<clang::ASTContext *const> units);

struct EndGate {
  // A function, or `fs/fuse`, and what is refused in it.
  absl::btree_set<std::pair<std::string, std::string>> refusals = {};
  // FR_FINISHED; none where no code uses it.
  std::optional<int64_t> finished = std::nullopt;
  absl::btree_set<std::string> callers_of_end = {};
  bool attaches = false;  // whether a function sets fuse_req.args
};

// `outside` are the functions of fs/iomap.
EndGate CheckEndUses(const FuseProgram &prog, const FuseProgram &outside,
                     const TrackedTypes &types);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_GATE_H_
