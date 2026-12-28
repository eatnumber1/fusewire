// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which locks a function of fs/fuse holds while it waits for the server's
// answer, and which it takes: a server that makes the kernel take one of them,
// as some notifications do, before it answers, waits for itself.
//
// Each path through each function that leads to a lock or to a request is run
// on abstract values (reply_runner.h).
#ifndef KERNEL_EXTRACT_LOCKS_H_
#define KERNEL_EXTRACT_LOCKS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"
#include "kernel/extract/opcodes.h"

namespace dcfs {

// The rows of the kernel on locks, sorted: table.txt says how they read.
// `requests` are the rows of its requests (analysis.h), `opcodes` its opcodes.
// What is not shown is a row `not derived`.
std::vector<std::string> LockRows(std::string_view kernel,
                                  std::span<clang::ASTContext *const> units,
                                  std::string_view root,
                                  std::span<const std::string> requests,
                                  std::span<const Opcode> opcodes);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_LOCKS_H_
