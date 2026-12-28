// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether fs/fuse's copies of a number of bytes copy all of them, in order, or
// fail:
// - fuse_copy_one, between a copy state and the kernel's memory;
// - fuse_copy_page or fuse_copy_folio, between a state and a part of a page,
//   which may give the pipe that part instead;
// - fuse_copy_pages or fuse_copy_folios, which has the last do so for each page
//   of a request.
// Each path through them is run (path_runner.h) both ways, to the daemon and
// from it, with what is left to copy as a value of its own: a copy takes from
// that, and the pointer, the offset and the number are followed until they say
// the same again. The room that is left in the state's page is followed too.
// The loop over the pages is run with up to three of them.
//
// Taken for granted:
// - memcpy does as it says, and kmap_local_folio and kmap_local_page give the
//   address of the page's bytes;
// - a request has each page that it counts, and nobody else changes it, or
//   which way the state copies, during the copy;
// - no page is moved in the place of the reply's (`move_pages`, `move_folios`):
//   that is read (user_memory_read.txt), as is which page the state has, how
//   much of it is for the bytes, and where (fuse_copy_fill).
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
