// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Where on the io_uring ring each part of a request goes: the header, each
// argument and the pages. The function that puts a request on the ring is run
// (path_runner.h) for each number of arguments that a request can have, with
// and without pages, with a first argument that has no size, and where the
// kernel and the program ask for zero copy; each path that does not fail must
// put the parts in the same places.
//
// Taken for granted:
// - nobody else changes a request or an entry while the request is copied, and
//   an entry has no zero copy of an earlier request then (`zero_copied`);
// - what is not followed, a function that is not of fs/fuse or a store to an
//   address that is not known, changes a request only where it was given that
//   or its arguments, and what was copied only where it was given a pointer
//   into the ring's headers or, once some is there, the payload: each of these
//   is refused;
// - fuse_copy_one, fuse_copy_pages and fuse_copy_folios copy what they are
//   given to the payload, one after the other, or fail, as the `whole` rows
//   have it (copy_whole.h). That they copy to the ring, and not from it, is
//   asked; that the iterator is the payload's is not (row_gaps.txt).
//
// Which bytes the registered buffer has is not derived.
#ifndef KERNEL_EXTRACT_RING_H_
#define KERNEL_EXTRACT_RING_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

namespace dcfs {

// A row for each function of fs/fuse that puts a request on the ring, or why
// it is not derived: table.txt says how they read. None for a kernel that has
// no ring.
std::vector<std::string> RingRows(std::string_view kernel,
                                  std::span<clang::ASTContext *const> units,
                                  std::string_view root);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_RING_H_
