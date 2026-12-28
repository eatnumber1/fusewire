// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/analysis_fixture.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "kernel/extract/analysis.h"

namespace dcfs {

std::string Derived(std::string_view site, std::string_view via,
                    std::string_view op, std::string_view in,
                    std::string_view out, std::string_view guard,
                    std::string_view flags, std::string_view compat) {
  return absl::StrCat("k fs/fuse/fixture.c:", site, " derived | via=", via,
                      " | op=", op, " | in=", in, " | out=", out, " | ", flags,
                      " | compat=", compat, " | guard=", guard);
}

std::string WhollyRefused(std::string_view site, std::string_view via,
                          std::string_view op, std::string_view in,
                          std::string_view out, std::string_view guard,
                          std::string_view flags) {
  std::string shape = Derived(site, via, op, in, out, guard, flags);
  std::string_view head = "derived | ";
  return absl::StrCat(
      "k fs/fuse/fixture.c:", site, " not derived: site not wholly derived | ",
      std::string_view(shape).substr(shape.find(head) + head.size()));
}

std::string Refused(std::string_view site, std::string_view why,
                    std::string_view op) {
  return absl::StrCat("k fs/fuse/fixture.c:", site, " not derived: ", why,
                      op.empty() ? "" : absl::StrCat(" | op=", op));
}

SliceOptions KernelStages() {
  return {.stages = {"fuse_adjust_compat"},
          .synchronous = {"__fuse_simple_request"}};
}

std::vector<std::string> RowsOfFiles(std::vector<SourceFile> files) {
  for (SourceFile &file : files) {
    file.code = absl::StrCat(kPrelude, file.code);
  }
  return RowsOfSources(files, KernelStages()).value();
}

std::vector<std::string> RowsOf(std::string_view code) {
  return RowsOfFiles(
      {{.name = "fs/fuse/fixture.c", .code = std::string(code)}});
}

absl::StatusOr<std::vector<std::string>> RowsOfUnits(
    const std::vector<SourceFile> &files,
    const std::vector<std::string> &arguments, std::string_view root,
    const SliceOptions &options) {
  std::vector<std::unique_ptr<clang::ASTUnit>> units;
  std::vector<clang::ASTContext *> contexts;
  for (const SourceFile &file : files) {
    absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
        ParseUnit(file.code, arguments, file.name);
    if (!unit.ok()) {
      return unit.status();
    }
    contexts.push_back(&(*unit)->getASTContext());
    units.push_back(*std::move(unit));
  }
  return KernelRows("k", contexts, root, options);
}

}  // namespace dcfs
