// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether the kernel waits for an answer to what it sends, and whether it may
// send an INTERRUPT for it. Both turn on bits of a request's flags: what a send
// sets before others have the request, and what a read or a ring asks of it
// then. How that is derived, and what is taken for granted:
// kernel/extract/answers.md.
#ifndef KERNEL_EXTRACT_ANSWERS_H_
#define KERNEL_EXTRACT_ANSWERS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"
#include "clang/AST/Expr.h"

namespace dcfs {

// `rows` with `reply=` and `interrupt=` in each derived one, and with the rows
// that say which requests are awaited where, and when they are interrupted:
// table.txt says how they read. What is not derived is `may`.
std::vector<std::string> WithAnswers(std::string_view kernel,
                                     std::span<clang::ASTContext *const> units,
                                     std::string_view root,
                                     std::vector<std::string> rows);

// Whether `call` hands a request on to whoever gives it to the server: by the
// pointer of the queue's operations, or by the list that it waits in.
bool HandsOnARequest(const clang::CallExpr &call);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_ANSWERS_H_
