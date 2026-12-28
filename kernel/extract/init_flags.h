// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the kernel offers in FUSE_INIT, and what each part of the answer
// changes: the flags it sends and when, what it sets of the connection for
// which answer, and who asks that later. The functions that make the request
// and take the answer are run on each path (path_runner.h).
#ifndef KERNEL_EXTRACT_INIT_FLAGS_H_
#define KERNEL_EXTRACT_INIT_FLAGS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

namespace dcfs {

// The rows of the kernel on FUSE_INIT, sorted: table.txt says how they read.
// What is not shown is a row `not derived`.
std::vector<std::string> InitRows(std::string_view kernel,
                                  std::span<clang::ASTContext *const> units,
                                  std::string_view root);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_INIT_FLAGS_H_
