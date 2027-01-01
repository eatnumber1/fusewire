// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The one claim that is open: that a request's `end` runs at most once is not
// shown for a kernel of 32 bits. There a direct read or write of a kvec
// (fuse_get_user_pages) is as long as the kvec is, up to max_read, which is
// 4 GiB - 1 where the server set none. What fuse_async_req_send returns for
// 2 GiB or more is negative, and fuse_direct_io frees the arguments of a request
// whose reply failed, though this one is on its way. Nobody has shown that no
// kvec is that long.
#ifndef KERNEL_EXTRACT_END_OPEN_H_
#define KERNEL_EXTRACT_END_OPEN_H_

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/container/btree_set.h"
#include "clang/AST/ASTContext.h"

namespace dcfs {

// The row for `kernel` that says so, in place of each other of a request's
// `end`, and of the refusal in `refusals`, which are FILE:FUNC and why. Where
// that refusal is not there, or not alone, one that says so is added. Nothing
// for 64 bits.
std::optional<std::string> OpenOn32Bits(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    absl::btree_set<std::pair<std::string, std::string>> &refusals);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_OPEN_H_
