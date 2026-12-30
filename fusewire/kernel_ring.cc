// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/kernel_ring.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "bedrock/proc_file.h"
#include "bedrock/status.h"

namespace fusewire {
namespace {

// The oldest release that fusewire supports, as major and minor.
constexpr std::pair<int, int> kOldest = {6, 18};

absl::Status RequireSupportedRelease(std::string_view path) {
  ASSIGN_OR_RETURN(std::string text, bedrock::ReadProcFile(path));
  std::string_view release = absl::StripAsciiWhitespace(text);
  // `6.18.68-0-virt`, `6.19-rc1`.
  std::vector<std::string_view> parts =
      absl::StrSplit(release, absl::ByAnyChar(".-"));
  std::pair<int, int> running;
  if (parts.size() < 2 || !absl::SimpleAtoi(parts[0], &running.first) ||
      !absl::SimpleAtoi(parts[1], &running.second)) {
    return bedrock::InternalErrorBuilder()
           << path << " has no release of Linux: `" << release << "`";
  }
  if (running >= kOldest) return absl::OkStatus();
  return bedrock::FailedPreconditionErrorBuilder()
         << "this kernel is Linux " << release << ": fusewire needs Linux "
         << kOldest.first << "." << kOldest.second << " or later";
}

}  // namespace

absl::Status RequireKernelRing(std::string_view path,
                               std::string_view release_path) {
  RETURN_IF_ERROR(RequireSupportedRelease(release_path));
  absl::StatusOr<std::string> state = bedrock::ReadProcFile(path);
  if (absl::IsNotFound(state.status())) {
    return bedrock::FailedPreconditionErrorBuilder()
           << "this kernel has no FUSE over io_uring, for there is no " << path
           << ": it needs Linux 6.18 or later with CONFIG_FUSE_IO_URING";
  }
  RETURN_IF_ERROR(state.status());
  if (absl::StartsWith(*state, "Y")) return absl::OkStatus();
  return bedrock::FailedPreconditionErrorBuilder()
         << "FUSE over io_uring is off in this kernel: write 1 to " << path
         << ", or boot with fuse.enable_uring=1, to turn it on";
}

}  // namespace fusewire
