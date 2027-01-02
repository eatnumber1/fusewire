// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/claims/unit.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/status.h"
#include "kernel/extract/bundle.h"
#include "kernel/extract/inputs.h"

namespace dcfs {
namespace {

// Where the log of the kernel's build is (//kernel/rows:rows.bzl).
constexpr std::string_view kLog = "/build/compile.log";

constexpr std::string_view kInclude = "-I";

// An argument as it is where /linux and /build are below `tree`, and where
// clang does not start in /build.
std::string Moved(std::string_view argument, std::string_view tree) {
  size_t equals = argument.find('=');
  // None is also one before the first character.
  size_t begin = argument.starts_with(kInclude) ? kInclude.size() : equals + 1;
  std::string_view option = argument.substr(0, begin);
  std::string_view path = argument.substr(begin);
  if (option == kInclude && !path.starts_with('/')) {
    return absl::StrCat(option, tree, "/build/", path);
  }
  bool is_moved = path.starts_with("/linux/") || path.starts_with("/build/");
  return is_moved ? absl::StrCat(option, tree, path) : std::string(argument);
}

}  // namespace

absl::StatusOr<ClaimUnit> ClaimUnitOf(const Files &bundle,
                                      std::string_view source,
                                      std::string_view claims,
                                      const Files &headers,
                                      std::string_view tree) {
  auto log = bundle.find(kLog);
  if (log == bundle.end()) {
    return NotFoundErrorBuilder() << "no " << kLog << " in the bundle";
  }
  ASSIGN_OR_RETURN(std::vector<std::string> given,
                   CompileArguments(log->second, source));
  ClaimUnit unit;
  for (const auto &[name, text] : bundle) {
    unit.files.emplace(absl::StrCat(tree, name), text);
  }
  std::string beside =
      absl::StrCat(tree, "/linux/", source.substr(0, source.rfind('/') + 1));
  std::string name = absl::StrCat(beside, "claims.c");
  auto add = [&](const std::string &path, std::string_view text) {
    if (unit.files.emplace(path, text).second) return absl::OkStatus();
    return absl::Status(AlreadyExistsErrorBuilder() << "there is a " << path);
  };
  RETURN_IF_ERROR(add(name, claims));
  for (const auto &[header, text] : headers) {
    RETURN_IF_ERROR(add(absl::StrCat(beside, header), text));
  }
  // fs/xfs is built with -I and its directory as two words. Here they are one.
  std::string option;
  for (const std::string &argument : given) {
    if (argument == kInclude) {
      option = argument;
      continue;
    }
    unit.arguments.push_back(
        Moved(absl::StrCat(std::exchange(option, ""), argument), tree));
  }
  // What clang gives before it optimizes, with the names of the source, which a
  // specification uses: as program_text of bedrock has it.
  for (std::string_view argument :
       {"-Xclang", "-disable-llvm-passes", "-fno-discard-value-names",
        "-fno-strict-aliasing", "-g0", "-S", "-emit-llvm"}) {
    unit.arguments.emplace_back(argument);
  }
  unit.arguments.push_back(std::move(name));
  return unit;
}

}  // namespace dcfs
