// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which files the VFS releases: by its own code those with FMODE_OPENED, which
// fs/fuse asks for from Linux 7.4 on. Derived from each path of it:
//   finish_open goes on only for a file without the bit, and the file has it
//   where that returned 0 and not where it failed, if it has a direct_IO;
//   __fput calls `release` only for a file that has it;
//   fs/fuse does not change it.
// Owed (G8): while a file is opened nobody else changes the bit.
#ifndef KERNEL_EXTRACT_OPENED_FILES_H_
#define KERNEL_EXTRACT_OPENED_FILES_H_

#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include "absl/container/btree_set.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Expr.h"
#include "kernel/extract/program.h"

namespace dcfs {

struct OpenedFiles {
  int64_t bit = 0;  // FMODE_OPENED; 0 where nothing asks for it
  absl::btree_set<std::string> refused = {};  // why it is not so
};

// Reads that in `callers`, units of the VFS, and in `fuse`. Nothing is asked
// for where `fuse` calls no finish_open.
OpenedFiles ReadOpenedFiles(const FuseProgram &fuse,
                            std::span<clang::ASTContext *const> callers);

// The constant that `e` masks the f_mode of a file with; nothing where it is
// another expression.
std::optional<int64_t> ModeAskedBy(const clang::Expr &e,
                                   const clang::ASTContext &context);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_OPENED_FILES_H_
