// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// By what each function of fs/fuse returns an error, whatever it asks and
// whether or not it sends: what a mount, an ioctl of /dev/fuse or a write to
// fusectl is refused for is in no reply and before no request.
#ifndef KERNEL_EXTRACT_FAILURES_H_
#define KERNEL_EXTRACT_FAILURES_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

namespace dcfs {

// The rows, sorted, and a `value` row for each name of a constant in them:
// table.txt says how they read. Each function that returns a number with a
// sign, or a pointer, and may return an error has one for each side of a
// condition by which it does, and one for what else it returns.
std::vector<std::string> FailureRows(std::string_view kernel,
                                     std::span<clang::ASTContext *const> units,
                                     std::string_view root);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_FAILURES_H_
