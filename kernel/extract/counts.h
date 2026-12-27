// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// An object that is sent when the last reference to what has it goes:
// RELEASE's, by fuse_file_put. That it was filled by then is the kernel's
// counting, no fact of a store: each who drops a reference took one, but the
// one who opened the file, who fills the object first. Part of it is not in
// fs/fuse (the VFS releases a file once), so a person reads it
// (counts_read.txt), and what is checked here is that the person read all of
// it.
#ifndef KERNEL_EXTRACT_COUNTS_H_
#define KERNEL_EXTRACT_COUNTS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "clang/AST/ASTContext.h"
#include "kernel/extract/read_functions.h"

namespace dcfs {

// `rows`, where each row of an object sent unfilled (table.h, kUnfilledRow) by
// a function NAME of `read` ends in ` | unsent=NAME`, and for each NAME a row
//   KERNEL counted NAME | FILE:FUNC FILE:FUNC | WORDS
// Fails unless all of NAME's body is `if (refcount_dec_and_test(&X->COUNT))`
// with no else, and unless its sources in `read` have every function of fs/fuse
// that names that COUNT, every one that names one of those, and so on however
// far up, and every table that holds one: one more may drop a reference it does
// not have. Only who names a source that ends in `=` is not asked for: the
// person read that a call of it leaves the count as it was. A table that
// EXPORT_SYMBOL makes is none. Fails too when NAME has no such row, so that no
// reading outlives its reason.
//
// Not checked: that the sources have what else the reading rests on, which no
// name leads to from the count (the code that ends a request, the VFS, iomap).
// The person lists those. Nor is a new function noticed that calls one through
// a table that was read, as `fuse_file_operations.release(...)` does: it names
// the table, and only who names a function is looked for.
absl::StatusOr<std::vector<std::string>> Counted(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::string_view root, const ReadFunctions &read,
    std::vector<std::string> rows);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_COUNTS_H_
