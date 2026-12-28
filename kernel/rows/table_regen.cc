// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Regenerates the checked-in table and conditions of a reply (table.txt,
// reply_conditions.txt) from the rows the kernels give (`bazel run
// //kernel/rows:table_regen`); each file's header, which a person edits,
// is kept. The arguments are the rows files of the kernels; then `--`, and for
// each other architecture `RELEASE ARCHITECTURE`, its rows file and x86-64's,
// from which architectures.txt is made. table_check_test says when the files
// are stale.
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "bedrock/environment.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/testonly/files.h"
#include "kernel/extract/table.h"

namespace dcfs {
namespace {

// The file at `path` with its header and the rows of `kind`.
absl::Status Rewrite(const std::string &path,
                     const std::vector<std::string> &texts, RowKind kind) {
  ASSIGN_OR_RETURN(std::string old, ReadFileToString(path));
  ASSIGN_OR_RETURN(std::string file, BuildFile(old, texts, kind));
  return WriteStringToFile(path, file);
}

// The same of architectures.txt, from what is after the `--`.
absl::Status RewriteArchitectures(const std::string &path,
                                  std::span<const std::string> arguments) {
  // `RELEASE ARCHITECTURE` and two files.
  constexpr size_t kEach = 3;
  std::vector<std::string> texts;
  for (size_t at = 0; at + kEach <= arguments.size(); at += kEach) {
    for (const std::string &file : arguments.subspan(at + 1, kEach - 1)) {
      ASSIGN_OR_RETURN(std::string text, ReadFileToString(file));
      texts.push_back(std::move(text));
    }
  }
  std::vector<ArchitectureRows> architectures;
  for (size_t i = 0; i + 1 < texts.size(); i += 2) {
    architectures.push_back({.name = arguments[i / 2 * kEach],
                             .rows = texts[i],
                             .x86_64 = texts[i + 1]});
  }
  ASSIGN_OR_RETURN(std::string old, ReadFileToString(path));
  return WriteStringToFile(path, ArchitecturesFile(old, architectures));
}

absl::Status Regenerate(std::span<const std::string> arguments) {
  auto rest = std::ranges::find(arguments, "--");
  if (rest == arguments.end()) {
    return bedrock::InvalidArgumentErrorBuilder() << "no `--` in the arguments";
  }
  auto count = static_cast<size_t>(std::distance(arguments.begin(), rest));
  std::span<const std::string> rows_files = arguments.first(count);
  ASSIGN_OR_RETURN(auto environment, ReadEnvironment());
  auto workspace = environment.find("BUILD_WORKSPACE_DIRECTORY");
  if (workspace == environment.end() || workspace->second.empty()) {
    return bedrock::FailedPreconditionErrorBuilder()
           << "run it with `bazel run`";
  }
  std::vector<std::string> texts;
  for (const std::string &path : rows_files) {
    ASSIGN_OR_RETURN(std::string text, ReadFileToString(path));
    texts.push_back(std::move(text));
  }
  std::string directory = absl::StrCat(workspace->second, "/kernel/extract/");
  RETURN_IF_ERROR(
      Rewrite(absl::StrCat(directory, "table.txt"), texts, RowKind::kTable));
  RETURN_IF_ERROR(Rewrite(absl::StrCat(directory, "reply_conditions.txt"),
                          texts, RowKind::kCondition));
  return RewriteArchitectures(absl::StrCat(directory, "architectures.txt"),
                              arguments.subspan(count + 1));
}

}  // namespace
}  // namespace dcfs

int main(int argc, char **argv) {
  std::span<char *> args = dcfs::SpanOf(argv, static_cast<size_t>(argc));
  std::span<char *> rest = args.subspan(1);
  absl::Status status =
      dcfs::Regenerate(std::vector<std::string>(rest.begin(), rest.end()));
  if (!status.ok()) {
    absl::FPrintF(stderr, "%v\n", status);
    return 1;
  }
  return 0;
}
