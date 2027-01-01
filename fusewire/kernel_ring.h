// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the running kernel allows: its switch for FUSE over io_uring, and by
// its release.
#ifndef FUSEWIRE_KERNEL_RING_H_
#define FUSEWIRE_KERNEL_RING_H_

#include <string_view>
#include <tuple>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace fusewire {

// The switch, which is off when the machine starts unless its administrator
// says otherwise (fs/fuse/dev_uring.c:enable_uring, Linux v6.18). It is there
// once the fuse module is loaded, which opening /dev/fuse does.
inline constexpr std::string_view kKernelRingSwitch =
    "/sys/module/fuse/parameters/enable_uring";

// What `uname -r` prints.
inline constexpr std::string_view kKernelRelease = "/proc/sys/kernel/osrelease";

// OK if this kernel is Linux 6.18 or later and has FUSE over io_uring turned
// on. Otherwise FAILED_PRECONDITION, with what the administrator can do in
// words. fusewire never turns the switch on itself: it is the whole machine's.
// This comes before the mount, for the kernel reads the switch at INIT.
//
// A release whose ring can use freed memory (formal/README.md) is not refused,
// for that would refuse distribution kernels that have the fix. A call that
// returns OK on one logs one warning.
absl::Status RequireKernelRing(
    std::string_view path = kKernelRingSwitch,
    std::string_view release_path = kKernelRelease);

// A release of Linux, as major, minor and patch.
using KernelVersion = std::tuple<int, int, int>;

// Where the answer of SyncInitIsSafe changes, as read in fs/fuse/dev.c of
// gregkh/linux at v6.18, .24, .25, .49, .50 and .71, v6.19 and .14, v7.0 and
// .14, v7.1 and .13, v7.2, .2, .3 and .15, v7.3 and .11, and v7.4, and of
// torvalds/linux at v7.3-rc1. 6.18.0 to .24 lack abort_on_kill, and .25 to
// .49 the wait for FR_FINISHED: this is the first of 6.18 with both.
inline constexpr KernelVersion kSyncInitFixed618 = {6, 18, 50};
// 6.19 lacks abort_on_kill, to its last release, v6.19.14.
inline constexpr KernelVersion kSyncInitPast618 = {6, 19, 0};
// From here on each release has both. 7.0.0 lacks abort_on_kill, and 7.0.14,
// 7.1 and 7.2.0 to .2 the wait. 7.0.1 to .13 were not read: 7.0.14, the last
// of 7.0, lacks it.
inline constexpr KernelVersion kSyncInitFixed = {7, 2, 3};

// Whether a mounter may ask this release of Linux for a synchronous FUSE_INIT
// (FUSE_DEV_IOC_SYNC_INIT, there from 6.18): only where a mounter killed while
// it waits for INIT is known to end safely (russ, 2026-12-31: "If it can be
// turned on let's do it? Otherwise we do it only on fixed kernels."). Without
// abort_on_kill (204aa22a686b) it waits for ever. With that, and without the
// wait for FR_FINISHED (64b0b5cacbd2), the kernel can use freed memory
// (fs/fuse/dev.c:request_wait_answer, Linux v7.3).
constexpr bool SyncInitIsSafe(KernelVersion release) {
  return (release >= kSyncInitFixed618 && release < kSyncInitPast618) ||
         release >= kSyncInitFixed;
}

// SyncInitIsSafe of the release that `release`, the text of kKernelRelease,
// names. Its numbers are read up to the first `-`, so `6.18.50-foo` and
// `6.18.50+` are 6.18.50, and `7.3.0-rc1` is 7.3.0. But one with `-rc` and a
// third number above 0 is a candidate of a stable release, which need not
// have all of it: it is read as the release before, `6.18.50-rc1` as 6.18.49.
// INTERNAL for a text with no release.
absl::StatusOr<bool> SyncInitIsSafeRelease(std::string_view release);

}  // namespace fusewire

#endif  // FUSEWIRE_KERNEL_RING_H_
