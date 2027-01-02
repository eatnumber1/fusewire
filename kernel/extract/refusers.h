// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Who it is that refuses where a row says only that somebody may.
#ifndef KERNEL_EXTRACT_REFUSERS_H_
#define KERNEL_EXTRACT_REFUSERS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

namespace dcfs {

// A row for each way to refuse an answer that is not by what a function
// returns, with each function of fs/fuse that does it; table.txt says how they
// read. `rows` are those of ReplyRows: a `may` in one of them that no function
// of fs/fuse is found for is a row that is not derived.
std::vector<std::string> RefusersRows(std::string_view kernel,
                                      std::span<clang::ASTContext *const> units,
                                      std::string_view root,
                                      std::span<const std::string> rows);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_REFUSERS_H_
