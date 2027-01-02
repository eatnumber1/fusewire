// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Writes a source of a kernel, with claims about it, as LLVM's text (unit.h):
//   compile BUNDLE SOURCE CLAIMS CLANG OUT [HEADER...]
// Each HEADER is beside the claims, which include it by its name.
// The kernel's files are in OUT.tree while clang runs.
#include <sys/types.h>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/subprocess.h"
#include "bedrock/testonly/files.h"
#include "kernel/claims/unit.h"
#include "kernel/extract/bundle.h"

namespace {

using ::bedrock::RunProgram;

// Makes each directory that `path` is below.
absl::Status MakeParents(std::string_view path) {
  // source: what mkdir(1) gives with the usual umask of 022.
  constexpr mode_t kMode = 0755;
  for (size_t at = path.find('/', 1); at != std::string_view::npos;
       at = path.find('/', at + 1)) {
    absl::Status made = bedrock::BackingMkdirat(bedrock::DirFd::kCwd,
                                                path.substr(0, at), kMode);
    if (!made.ok() && !absl::IsAlreadyExists(made)) return made;
  }
  return absl::OkStatus();
}

absl::Status WriteTree(const dcfs::Files &files) {
  for (const auto &[name, text] : files) {
    RETURN_IF_ERROR(MakeParents(name));
    RETURN_IF_ERROR(bedrock::WriteStringToFile(name, text));
  }
  return absl::OkStatus();
}

absl::Status Run(std::vector<std::string> arguments) {
  // source: the line above that says how to call it.
  constexpr size_t kCount = 5;
  if (arguments.size() < kCount) {
    return dcfs::InvalidArgumentErrorBuilder()
           << "usage: compile BUNDLE SOURCE CLAIMS CLANG OUT [HEADER...]";
  }
  dcfs::Files headers;
  for (const std::string &path : std::span(arguments).subspan(kCount)) {
    ASSIGN_OR_RETURN(headers[path.substr(path.rfind('/') + 1)],
                     bedrock::ReadFileToString(path));
  }
  arguments.resize(kCount);
  std::string out = std::move(arguments.back());
  arguments.pop_back();
  std::string clang = std::move(arguments.back());
  arguments.pop_back();
  ASSIGN_OR_RETURN(std::string claims,
                   bedrock::ReadFileToString(arguments.back()));
  ASSIGN_OR_RETURN(std::string bundle,
                   bedrock::ReadFileToString(arguments.front()));
  ASSIGN_OR_RETURN(dcfs::Files files, dcfs::Unbundled(bundle));
  std::string tree = absl::StrCat(out, ".tree");
  ASSIGN_OR_RETURN(
      dcfs::ClaimUnit unit,
      dcfs::ClaimUnitOf(files, arguments[1], claims, headers, tree));
  RETURN_IF_ERROR(WriteTree(unit.files));
  std::vector<std::string> command = {clang, "-o", out};
  command.insert(command.end(), unit.arguments.begin(), unit.arguments.end());
  ASSIGN_OR_RETURN(bedrock::ProgramRun run,
                   RunProgram(clang, command, bedrock::Capture::kNothing));
  bedrock::RemoveAll(tree);
  if (run.wait_status != 0) {
    return dcfs::InternalErrorBuilder() << "clang failed";
  }
  return absl::OkStatus();
}

}  // namespace

int main(int argc, char *absl_nonnull *absl_nonnull argv) {
  std::span<char *absl_nonnull> given =
      bedrock::SpanOf(argv, static_cast<size_t>(argc)).subspan(1);
  absl::Status status = Run({given.begin(), given.end()});
  if (status.ok()) return 0;
  absl::FPrintF(stderr, "compile: %v\n", status);
  return 1;
}
