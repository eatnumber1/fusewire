// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a function of fs/fuse returns before it sends a request that it may
// send, and by which condition: a server sees no request then, and the program
// gets an answer all the same. Each function that may send one of an opcode, by
// calls of a name, has a row for each side of a condition after which it no
// more can (refusals.h, GivenUpBefore). What a function that it calls gives up
// by is in the rows of that one, if that one may send a request too: else the
// row says only that it is what that one returns.
#ifndef KERNEL_EXTRACT_BEFORE_SEND_H_
#define KERNEL_EXTRACT_BEFORE_SEND_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "clang/AST/ASTContext.h"
#include "kernel/extract/opcodes.h"

namespace dcfs {

// The rows, sorted, and a `value` row for each name of a constant in them:
// table.txt says how they read. `requests` are the rows of
// the requests of the kernel (analysis.h), `opcodes` its opcodes. Fails where
// a function makes requests of several opcodes by several calls of one
// function: nobody says then which call is of which.
absl::StatusOr<std::vector<std::string>> BeforeSendRows(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    std::string_view root, std::span<const std::string> requests,
    std::span<const Opcode> opcodes);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_BEFORE_SEND_H_
