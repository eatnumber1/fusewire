// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which locks the rest of the kernel has when it calls a function of fs/fuse
// through a table of operations. What the rows say, and which calls have none,
// is at `locks` in table.txt.
#ifndef KERNEL_EXTRACT_CALLER_LOCKS_H_
#define KERNEL_EXTRACT_CALLER_LOCKS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

namespace dcfs {

// The rows on `kernel`, of `units`, those of fs/fuse, and `callers`, the files
// that call it, or a `not derived` row for each function of the latter that is
// not understood. `root` is the kernel's tree.
std::vector<std::string> CallerLockRows(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::span<clang::ASTContext *const> callers, std::string_view root);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_CALLER_LOCKS_H_
