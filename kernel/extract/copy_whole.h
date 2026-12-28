// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether fs/fuse's copies of a number of bytes, between a copy state and the
// kernel's memory, copy all of them, in order, or fail: fuse_copy_one,
// fuse_copy_page (fuse_copy_folio) and fuse_copy_pages (fuse_copy_folios). Each
// path through them is run, to the daemon and from it, with what is left to
// copy as a value of its own. How, and what is taken for granted:
// kernel/extract/copies.md.
#ifndef KERNEL_EXTRACT_COPY_WHOLE_H_
#define KERNEL_EXTRACT_COPY_WHOLE_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"
#include "kernel/extract/read_functions.h"

namespace dcfs {

struct WholeCopies {
  // A row that says so, or a refusal that says why not: table.txt.
  std::vector<std::string> rows = {};
  // The functions where it is so, and those that copy for them, with the
  // argument that leads to the bytes.
  ReadFunctions functions = {};
};

WholeCopies FollowWholeCopies(std::string_view kernel,
                              std::span<clang::ASTContext *const> units,
                              std::string_view root);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_COPY_WHOLE_H_
