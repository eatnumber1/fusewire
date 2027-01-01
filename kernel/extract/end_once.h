// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether a FUSE request's `end` callback runs at most once, and never when
// sending the request failed (end_once.md).
#ifndef KERNEL_EXTRACT_END_ONCE_H_
#define KERNEL_EXTRACT_END_ONCE_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

#include "kernel/extract/end_unproved.h"

namespace dcfs {

// The `end` rows of `kernel`, derived from `units` (fs/fuse, with `root`
// stripped from file names) and `callers` (external units like iomap that call
// back through a local operations table):
//   KERNEL end FILE:FUNC | at most once, by atomic FR_FINISHED
//   KERNEL end FILE:FUNC | at most once; never when it fails
//   KERNEL end FILE:FUNC | at most once; may run when it returns an error
// plus `not derived` rows for anything broken or unfollowed. `prior_rows`
// supplies already-derived `counted` rows for reference-counted owners. `bodies`
// are units that have the body of what fs/fuse calls (read_bodies.h).
// `unproved` are facts that are taken for true.
std::vector<std::string> EndOnceRows(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::string_view root, std::span<const std::string> prior_rows = {},
    std::span<clang::ASTContext *const> callers = {},
    std::span<clang::ASTContext *const> bodies = {},
    const UnprovedFacts &unproved = {});

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_ONCE_H_
