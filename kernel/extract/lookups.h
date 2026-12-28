// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which nodes in the daemon's replies the kernel counts as looked up. Each that
// it counts comes back in a FORGET, and no other does: a daemon that counts
// otherwise keeps a node for ever, or drops one that the kernel still has.
//
// Each path through a function that reads the nodeid of an entry in a reply is
// run on abstract values. On each, one lookup of that node is counted, or a
// FORGET of one is sent for it at once, or it is neither, and then what the
// path asked of the entry says so. What is taken for granted is in lookups.cc.
#ifndef KERNEL_EXTRACT_LOOKUPS_H_
#define KERNEL_EXTRACT_LOOKUPS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"
#include "kernel/extract/opcodes.h"

namespace dcfs {

// The rows of the kernel on the lookups that it counts, sorted: table.txt says
// how they read. `requests` are the rows of its requests (analysis.h),
// `opcodes` its opcodes. What is not shown is a row `not derived`.
std::vector<std::string> LookupRows(std::string_view kernel,
                                    std::span<clang::ASTContext *const> units,
                                    std::string_view root,
                                    std::span<const std::string> requests,
                                    std::span<const Opcode> opcodes);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_LOOKUPS_H_
