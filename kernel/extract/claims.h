// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The rows that say what a function of fs/fuse returns (replies.h), as claims
// about its source for bedrock's prover (//kernel/claims): each is a function
// of C over the same parameters that is true for whatever they are, in a file
// that includes the source.
#ifndef KERNEL_EXTRACT_CLAIMS_H_
#define KERNEL_EXTRACT_CLAIMS_H_

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/btree_map.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/program.h"

namespace dcfs {

// The claims of a kernel's rows. claims.md says how they read.
struct Claims {
  // The claims about each source, as the file of C that has them.
  absl::btree_map<std::string, std::string> files = {};
  // A line for each claim, and for each row that has none.
  std::vector<std::string> list = {};
};

// Adds the claims of row N of `f`, whose conditions say what it returns by the
// values that it is called with; or why it has none. `root` is the kernel's
// tree.
void AddClaims(const FuseFunction &f, size_t n, const clang::Stmt &branch,
               const Paths &paths, const FuseProgram &program,
               std::string_view root, Claims &claims);
// The same of a row that says that `f` returns whether `value` holds, by `end`.
void AddClaimsOfPredicate(const FuseFunction &f, size_t n,
                          const clang::ReturnStmt &end,
                          const clang::Expr &value, const FuseProgram &program,
                          std::string_view root, Claims &claims);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_CLAIMS_H_
