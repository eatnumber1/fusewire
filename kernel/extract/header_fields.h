// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What fs/fuse puts in the header of a request that is made of a `struct
// fuse_args`: each store in a field of it, as it is written, and of its length,
// that it is the size of the header and of each argument.
#ifndef KERNEL_EXTRACT_HEADER_FIELDS_H_
#define KERNEL_EXTRACT_HEADER_FIELDS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

namespace dcfs {

// A row for each function of fs/fuse and field of the header that it stores in,
// or why it is not derived what a function does with one: table.txt says how
// they read.
//
// The length is derived by running the function (path_runner.h) for each number
// of arguments that a request can have. Taken for granted: nobody else changes
// the arguments of a request, or how many it has, while it is made.
std::vector<std::string> HeaderRows(std::string_view kernel,
                                    std::span<clang::ASTContext *const> units,
                                    std::string_view root);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_HEADER_FIELDS_H_
