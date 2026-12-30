// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The kernel's own switch for FUSE over io_uring.
#ifndef FUSEWIRE_KERNEL_RING_H_
#define FUSEWIRE_KERNEL_RING_H_

#include <string_view>

#include "absl/status/status.h"

namespace fusewire {

// The switch, which is off when the machine starts unless its administrator
// says otherwise (fs/fuse/dev_uring.c:enable_uring, Linux v6.18). It is there
// once the fuse module is loaded, which opening /dev/fuse does.
inline constexpr std::string_view kKernelRingSwitch =
    "/sys/module/fuse/parameters/enable_uring";

// What `uname -r` prints.
inline constexpr std::string_view kKernelRelease = "/proc/sys/kernel/osrelease";

// OK if this kernel is Linux 6.18 or later, the oldest that fusewire supports,
// and has FUSE over io_uring turned on. Otherwise FAILED_PRECONDITION, with
// what the administrator can do in words. fusewire never turns the switch on
// itself: it is the whole machine's, and off may be on purpose. The kernel
// offers the ring to a mount only if the switch is on when it sends INIT, so
// this comes before the mount.
absl::Status RequireKernelRing(
    std::string_view path = kKernelRingSwitch,
    std::string_view release_path = kKernelRelease);

}  // namespace fusewire

#endif  // FUSEWIRE_KERNEL_RING_H_
