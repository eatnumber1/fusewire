// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a function of fs/fuse may wait for in the rest of the kernel: a server
// that writes a notification before it has answered a READ waits for the folios
// that the READ has locked, in invalidate_inode_pages2_range.
//
// It goes by who calls whom, and by no path: whatever a function names, it may
// call. So it finds too much rather than too little.
#ifndef KERNEL_EXTRACT_OUTSIDE_WAITS_H_
#define KERNEL_EXTRACT_OUTSIDE_WAITS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"
#include "kernel/extract/opcodes.h"

namespace dcfs {

// The rows on `kernel`, sorted: `outside` in table.txt says how they read.
// `units` are those of fs/fuse, `others` the files of the rest that are read,
// `requests` the rows of the kernel's requests (analysis.h), `opcodes` its
// opcodes. `root` is the kernel's tree.
std::vector<std::string> OutsideWaitRows(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::span<clang::ASTContext *const> others, std::string_view root,
    std::span<const std::string> requests, std::span<const Opcode> opcodes);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_OUTSIDE_WAITS_H_
