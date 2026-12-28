// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// How much of a request a read of /dev/fuse gives: the header, then each
// argument, the last by pages where the request says so. How that is derived,
// and what is taken for granted: kernel/extract/copies.md.
#ifndef KERNEL_EXTRACT_READ_REQUEST_H_
#define KERNEL_EXTRACT_READ_REQUEST_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

namespace dcfs {

// A row for fuse_copy_args and for each function of fs/fuse that gives a
// request to a copy state that it is given, or why it is not derived: table.txt
// says how they read.
std::vector<std::string> ReadRequestRows(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::string_view root);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_READ_REQUEST_H_
