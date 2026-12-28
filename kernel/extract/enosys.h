// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the kernel makes of ENOSYS as the answer to a request: a server that
// lacks a request says so by it. For some the kernel keeps that for as long as
// the mount lives, sends no more of them, and answers its callers itself; for
// the others it is an error like any other. Each path through each function
// that asks an answer for ENOSYS is run (reply_runner.h).
#ifndef KERNEL_EXTRACT_ENOSYS_H_
#define KERNEL_EXTRACT_ENOSYS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"
#include "kernel/extract/opcodes.h"

namespace dcfs {

// The rows of the kernel on ENOSYS, sorted: table.txt says how they read.
// `requests` are the rows of its requests (analysis.h), `opcodes` its opcodes.
// What is not shown is a row `not derived`.
std::vector<std::string> EnosysRows(std::string_view kernel,
                                    std::span<clang::ASTContext *const> units,
                                    std::string_view root,
                                    std::span<const std::string> requests,
                                    std::span<const Opcode> opcodes);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_ENOSYS_H_
