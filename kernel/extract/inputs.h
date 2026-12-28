// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the extractor reads besides the kernel's source: the compile command
// kbuild gave the kernel's own build of each file.
#ifndef KERNEL_EXTRACT_INPUTS_H_
#define KERNEL_EXTRACT_INPUTS_H_

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"

namespace dcfs {

// The lines of `text` that are not blank and not `#` comments, stripped.
std::vector<std::string> ListLines(std::string_view text);

// A command that compiles one source, as `make V=1` prints it.
struct CompileCommand {
  std::string line;
  std::string source;
  // Its words without the compiler, the compile-only, output and
  // dependency-file arguments, and the source.
  std::vector<std::string> arguments = {};
};

// Each line of `log` that is one, of the clang compiler.
std::vector<CompileCommand> CompileCommands(std::string_view log);

// The arguments of the command for the file whose path ends in `source` in
// `log`.
absl::StatusOr<std::vector<std::string>> CompileArguments(
    std::string_view log, std::string_view source);

// The sources of a kernel's fs/fuse, split into those the engine reads and
// those listed as excluded.
struct UnitSplit {
  std::vector<std::string> analysed;
  std::vector<std::string> excluded;
};

// O6, all units: every file of `present` (paths of the tree, such as
// `fs/fuse/dev.c`) has a compile command in `log` (and is analysed) or is
// listed in `excluded_lines` as `FILE | not built in this config`. A file that
// is neither, and any other reason, fail by name. The list is for every kernel,
// so one may lack a file of it, or build it.
absl::StatusOr<UnitSplit> SplitUnits(
    const std::vector<std::string> &present,
    const std::vector<std::string> &excluded_lines, std::string_view log);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_INPUTS_H_
