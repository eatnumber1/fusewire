// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/kernel_ring.h"

#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "absl/log/log.h"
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

// The oldest release that fusewire supports (russ, 2026-12-30).
constexpr KernelVersion kOldest = {6, 18, 0};
// The last release of 6.18's line with the fault of the ring (formal/README.md).
constexpr KernelVersion kLastFaulty618 = {6, 18, 38};
// The first of that line without the fault (formal/README.md).
constexpr KernelVersion kFixed618 = {6, 18, 39};
// The first release after that line, which has the fault (formal/README.md).
constexpr KernelVersion kFirst619 = {6, 19, 0};
// The last release with the fault (formal/README.md).
constexpr KernelVersion kLastFaulty71 = {7, 1, 3};
// The first of its line without the fault (formal/README.md).
constexpr KernelVersion kFixed71 = {7, 1, 4};

// Whether a release that fusewire supports has the known fault.
constexpr bool HasKnownFault(KernelVersion running) {
  return running < kFixed618 || (running >= kFirst619 && running < kFixed71);
}
static_assert(HasKnownFault(kOldest));
static_assert(HasKnownFault(kLastFaulty618));
static_assert(!HasKnownFault(kFixed618));
static_assert(HasKnownFault(kFirst619));
static_assert(HasKnownFault(kLastFaulty71));
static_assert(!HasKnownFault(kFixed71));

// The last release of 6.18 without the wait for FR_FINISHED (fs/fuse/dev.c of
// v6.18.49).
constexpr KernelVersion kSyncInitLastUnfixed618 = {6, 18, 49};
// The last before kSyncInitFixed without it (fs/fuse/dev.c of v7.2.2).
constexpr KernelVersion kSyncInitLastUnfixed = {7, 2, 2};
// Both sides of each edge of SyncInitIsSafe, and the oldest release.
static_assert(!SyncInitIsSafe(kOldest));
static_assert(!SyncInitIsSafe(kSyncInitLastUnfixed618));
static_assert(SyncInitIsSafe(kSyncInitFixed618));
static_assert(!SyncInitIsSafe(kSyncInitPast618));
static_assert(!SyncInitIsSafe(kSyncInitLastUnfixed));
static_assert(SyncInitIsSafe(kSyncInitFixed));

// The numbers of `6.18.68-0-virt` or `6.19-rc1`, whose third is 0 if it has
// none. `path`, where it was read, is for the error.
absl::StatusOr<KernelVersion> ParseRelease(std::string_view release,
                                           std::string_view path) {
  std::vector<std::string_view> parts =
      absl::StrSplit(release.substr(0, release.find('-')), '.');
  int major = 0;
  int minor = 0;
  int patch = 0;
  if (parts.size() < 2 || !absl::SimpleAtoi(parts[0], &major) ||
      !absl::SimpleAtoi(parts[1], &minor)) {
    return bedrock::InternalErrorBuilder()
           << path << " has no release of Linux: `" << release << "`";
  }
  if (parts.size() > 2) {
    // `68+` is 68.
    std::string_view digits =
        parts[2].substr(0, parts[2].find_first_not_of("0123456789"));
    if (!absl::SimpleAtoi(digits, &patch)) patch = 0;
  }
  return KernelVersion(major, minor, patch);
}

// Whether the release at `path`, which fusewire must support, has the known
// fault. `release` gets its text.
absl::StatusOr<bool> RequireSupportedRelease(std::string_view path,
                                             std::string &release) {
  ASSIGN_OR_RETURN(std::string text, bedrock::ReadProcFile(path));
  release = absl::StripAsciiWhitespace(text);
  ASSIGN_OR_RETURN(KernelVersion running, ParseRelease(release, path));
  if (running >= kOldest) return HasKnownFault(running);
  return bedrock::FailedPreconditionErrorBuilder()
         << "this kernel is Linux " << release << ": fusewire needs Linux "
         << std::get<0>(kOldest) << "." << std::get<1>(kOldest) << " or later";
}

}  // namespace

absl::StatusOr<bool> SyncInitIsSafeRelease(std::string_view release) {
  ASSIGN_OR_RETURN(KernelVersion running,
                   ParseRelease(release, kKernelRelease));
  auto [major, minor, patch] = running;
  if (patch > 0 && absl::StrContains(release, "-rc")) --patch;
  return SyncInitIsSafe({major, minor, patch});
}

absl::Status RequireKernelRing(std::string_view path,
                               std::string_view release_path) {
  std::string release;
  ASSIGN_OR_RETURN(bool has_fault,
                   RequireSupportedRelease(release_path, release));
  absl::StatusOr<std::string> state = bedrock::ReadProcFile(path);
  if (absl::IsNotFound(state.status())) {
    return bedrock::FailedPreconditionErrorBuilder()
           << "this kernel has no FUSE over io_uring, for there is no " << path
           << ": it needs Linux 6.18 or later with CONFIG_FUSE_IO_URING";
  }
  RETURN_IF_ERROR(state.status());
  if (absl::StartsWith(*state, "Y")) {
    if (has_fault) {
      LOG(WARNING)
          << "Linux " << release
          << " may have a bug in FUSE over io_uring: if the mount ends "
             "while a reply is under way, the kernel may write to "
             "memory that it has freed. Update to 6.18.39, 7.1.4, 7.2 "
             "or later, unless your distribution has the fix";
    }
    return absl::OkStatus();
  }
  return bedrock::FailedPreconditionErrorBuilder()
         << "FUSE over io_uring is off in this kernel: write 1 to " << path
         << ", or boot with fuse.enable_uring=1, to turn it on";
}

}  // namespace fusewire
