// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the fields of a request's own struct may hold, a `struct fuse_*_in` of
// include/uapi/linux/fuse.h: 0, and what fs/fuse stores in them. So a padding
// that nobody stores in is shown to be 0.
#ifndef KERNEL_EXTRACT_ARGUMENT_FIELDS_H_
#define KERNEL_EXTRACT_ARGUMENT_FIELDS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

namespace dcfs {

// A row for each field of each such struct that fs/fuse makes, and for what
// each function stores in one, or why that is not derived (table.txt).
//
// Such a struct has to be all 0 before anything else is done with it, and to be
// used by its type and the names of its fields alone, so no store is missed. In
// which order they are, and which request has the struct, is not looked at: a
// field MAY hold each value. Taken for granted: kzalloc's memory is 0, and who
// reads the arguments of a request (fuse_copy_args) changes none.
std::vector<std::string> ArgumentFieldRows(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::string_view root);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_ARGUMENT_FIELDS_H_
