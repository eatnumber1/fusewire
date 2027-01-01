// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// An object that is sent when the last reference to what has it goes:
// RELEASE's, by fuse_file_put. By then a request was always made of it, which
// follows from the count of references alone (references.h).
#ifndef KERNEL_EXTRACT_COUNTS_H_
#define KERNEL_EXTRACT_COUNTS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

namespace dcfs {

// `rows`, with what the counts of references show of each object sent unfilled
// (table.h, kUnfilledRow) by a function NAME of FILE whose body is all
// `if (refcount_dec_and_test(&X->COUNT))`, with no else. Where it is always
// filled by then, each such row ends in ` | unsent=NAME`, and there is a row
//   KERNEL counted FILE:NAME | count=STRUCT.COUNT | held in=STRUCT.FIELD
// with the fields that have a reference for the memory they are in, or `-`. And
// where that is not shown, those rows are as they were, and there is
//   KERNEL FILE:NAME not derived: the references STRUCT.COUNT counts: WHY
// `callers` are units outside fs/fuse, whose functions call back those of
// `units` (references.h).
std::vector<std::string> Counted(std::string_view kernel,
                                 std::span<clang::ASTContext *const> units,
                                 std::span<clang::ASTContext *const> callers,
                                 std::string_view root,
                                 std::vector<std::string> rows);

// What `rows`, with the `end` rows of `kernel`, lack for its `counted` rows,
// which take for granted that kSendsInBackground never runs `end` where it
// fails (references.h):
//   KERNEL FILE:NAME not derived: the references it counts: WHY
// for each row `counted FILE:NAME`; nothing where a row `end` says that.
std::vector<std::string> SendsNotShown(std::string_view kernel,
                                       std::span<const std::string> rows);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_COUNTS_H_
