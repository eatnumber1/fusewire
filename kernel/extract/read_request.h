// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// How much of a request a read of /dev/fuse gives: the header, then each
// argument, the last by pages where the request says so. The function that
// gives a request to a reader is run (path_runner.h) for each number of
// arguments that a request can have, with and without pages, and so is
// fuse_copy_args by itself, which copies a reply's too. A path that says it
// gave a request must have copied all of that one, in that order, and return
// the length that its header has; any other must fail, or copy nothing of a
// request: an interrupt and a FORGET are messages of their own.
//
// Taken for granted:
// - fuse_copy_one, fuse_copy_pages and fuse_copy_folios copy what they are
//   given, or fail, as the `whole` rows have it (copy_whole.h), leave the
//   state's request as it is, and fail with a number below 0;
// - nobody else changes a request while it is copied, and what is not of
//   fs/fuse and is given a place in one that is not the header, or assembly,
//   changes that place alone.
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
