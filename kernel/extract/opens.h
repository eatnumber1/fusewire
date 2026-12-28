// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which replies to an OPEN, an OPENDIR, a CREATE and a TMPFILE the kernel sends
// a RELEASE or a RELEASEDIR for: a server frees what the file handle in one
// stands for by them, so it must know when none comes. Each path through each
// function that has such a reply is run (reply_runner.h).
#ifndef KERNEL_EXTRACT_OPENS_H_
#define KERNEL_EXTRACT_OPENS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"
#include "kernel/extract/opcodes.h"

namespace dcfs {

// The rows of the kernel on what is released, sorted: table.txt says how they
// read. `requests` are the rows of its requests (analysis.h), `opcodes` its
// opcodes. What is not shown is a row `not derived`.
std::vector<std::string> OpenRows(std::string_view kernel,
                                  std::span<clang::ASTContext *const> units,
                                  std::string_view root,
                                  std::span<const std::string> requests,
                                  std::span<const Opcode> opcodes);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_OPENS_H_
