// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Runs fs/fuse, and what it calls of fs/iomap, on the states of end_state.h:
// each path of each function, for each state it is called in. What each step
// does to a state is in end_runner.cc; what that rests on is in end_once.md.
#ifndef KERNEL_EXTRACT_END_RUNNER_H_
#define KERNEL_EXTRACT_END_RUNNER_H_

#include <cstdint>
#include <string>
#include <utility>

#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_set.h"
#include "clang/AST/Expr.h"
#include "kernel/extract/end_unproved.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"

namespace dcfs {

struct EndRuns {
  // What may run `end` twice, or cannot be told: a function, and why.
  absl::btree_set<std::pair<std::string, std::string>> refusals = {};
  // The functions that send the fuse_args they are given, and whether `end` may
  // run on them when they return an error.
  absl::btree_map<std::string, bool> senders = {};
};

// `counted` are the counts of references, as `fuse_file.count`, and `finished`
// is the number of FR_FINISHED. `error_calls` are those of EndGate.
EndRuns RunEnds(const FuseProgram &ours, const FuseProgram &outside,
                const TrackedTypes &types,
                const absl::btree_set<std::string> &counted, int64_t finished,
                const absl::flat_hash_set<const clang::CallExpr *> &error_calls,
                const UnprovedFacts &unproved,
                const absl::btree_set<std::string> &overlapped);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_RUNNER_H_
