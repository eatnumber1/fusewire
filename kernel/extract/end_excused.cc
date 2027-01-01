// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/end_excused.h"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "kernel/extract/program.h"
#include "kernel/extract/releases.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

constexpr std::string_view kFrees = "process_init_reply";
constexpr std::string_view kWhere = "fs/fuse/inode.c:process_init_reply";
constexpr std::string_view kCaller = "fuse_send_init";

bool IsNamedIn(std::span<const clang::Stmt *const> stmts) {
  return absl::c_any_of(stmts, [](const clang::Stmt *absl_nonnull s) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    const auto *f = ref == nullptr
                        ? nullptr
                        : llvm::dyn_cast<clang::FunctionDecl>(ref->getDecl());
    return f != nullptr && NameOf(f) == kFrees;
  });
}

bool IsNamedIn(const clang::VarDecl &variable) {
  const clang::Expr *init = variable.getAnyInitializer();
  if (init == nullptr) {
    return false;
  }
  Statements in;
  in.TraverseStmt(const_cast<clang::Expr *>(init));
  return IsNamedIn(in.all);
}

bool IsNamedByCallerAlone(const FuseProgram &prog) {
  return absl::c_all_of(prog.functions(),
                        [](const auto &f) {
                          return NameOf(f->decl) == kCaller ||
                                 !IsNamedIn(f->stmts);
                        }) &&
         absl::c_none_of(prog.variables(),
                         [](const clang::VarDecl *absl_nonnull variable) {
                           return IsNamedIn(*variable);
                         });
}

}  // namespace

void ExcuseSyncInit(
    std::string_view kernel, const FuseProgram &prog,
    absl::btree_set<std::pair<std::string, std::string>> &refusals) {
  absl::StatusOr<Release> release = ParseRelease(kernel);
  if (!release.ok() || !SyncInitFrees(*release)) {
    return;
  }
  size_t excused = absl::erase_if(refusals, [](const auto &refusal) {
    return refusal.first == kWhere &&
           absl::StartsWith(refusal.second,
                            "frees arguments that a request points to") &&
           absl::StrContains(refusal.second, ", called by fuse_send_init");
  });
  if (excused != 1 || !IsNamedByCallerAlone(prog)) {
    refusals.insert({std::string(kWhere),
                     "is excused for a use after free (end_excused.h) that is "
                     "not there, or not fuse_send_init's alone"});
  }
}

}  // namespace dcfs
