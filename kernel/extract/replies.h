// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the kernel holds the daemon's answers to: every condition in fs/fuse on
// what the daemon wrote (said.h), or that is asked only where one says so, and
// what follows from it (outcomes.h; design: "The rules of a reply").
#ifndef KERNEL_EXTRACT_REPLIES_H_
#define KERNEL_EXTRACT_REPLIES_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "clang/AST/ASTContext.h"
#include "kernel/extract/claims.h"
#include "kernel/extract/opcodes.h"
#include "kernel/extract/read_functions.h"

namespace dcfs {

struct Replies {
  std::vector<std::string> rows = {};
  // One for each function that asks anything of what the daemon wrote: what it
  // refuses by but the conditions that have a row (refusals.h).
  std::vector<std::string> refusals = {};
  // Those rows as claims for a proof, and which are none (claims.h).
  Claims claims = {};
};

// A row for each condition whose sides come to different ends, the Nth of its
// function, and for each function that says whether something holds of what the
// daemon wrote; a row (kAskedRow) for each other condition; and one for each
// rule of `read`, which a person read; and one for each name in them that each
// architecture has a value of its own for (written.h). table.txt says how they
// read; where one says `may`, that is all that is known. `requests` and
// `opcodes` say whose answer a condition is about (askers.h). Fails on a struct
// of the kernel's include/uapi/linux/fuse.h whose name does not say who writes
// it, and that said.cc does not list.
absl::StatusOr<Replies> ReplyRows(std::string_view kernel,
                                  std::span<clang::ASTContext *const> units,
                                  std::string_view root,
                                  const ReadFunctions &read,
                                  std::span<const std::string> requests,
                                  std::span<const Opcode> opcodes);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_REPLIES_H_
