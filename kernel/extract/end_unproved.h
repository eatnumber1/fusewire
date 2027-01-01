// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The facts about the kernel that end_once.h takes for true though nothing
// shows them yet (end_unproved.txt, which says what each proof must show). When
// a proof lands, its line goes.
#ifndef KERNEL_EXTRACT_END_UNPROVED_H_
#define KERNEL_EXTRACT_END_UNPROVED_H_

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "kernel/extract/kernel_functions.h"

namespace dcfs {

struct UnprovedFacts {
  // What the others point into.
  absl_nullable std::unique_ptr<const std::string> text = {};
  // Functions outside fs/fuse, and what they do with what they are given.
  std::vector<KernelFunction> functions = {};
  // Functions that return an error, or at most their argument of that number.
  std::vector<std::pair<KernelFunction, unsigned>> at_most = {};
  // Functions of fs/fuse that, where they return true, leave their first
  // argument, a request, to nobody but who calls them.
  std::vector<KernelFunction> takes_alone = {};
  // Functions outside fs/fuse that are given the address of a part of a
  // fuse_io_priv, and change no other part (end_steady.h).
  std::vector<KernelFunction> keeps_to_part = {};
};

// The facts of `list`, whose lines are
//   NAME | DOES | HEADER | TYPE | what its proof must show
// where DOES is `makes`, `reads`, `frees`, `at-most N`, `takes-alone` or
// `keeps-to-part`. An error for another line.
absl::StatusOr<UnprovedFacts> ParseUnproved(std::string_view list);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_UNPROVED_H_
