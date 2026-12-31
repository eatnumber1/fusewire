// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A mount of a FUSE device, for the tests that serve it with a ring.
#ifndef FUSEWIRE_GUEST_RING_MOUNT_H_
#define FUSEWIRE_GUEST_RING_MOUNT_H_

#include <string>
#include <string_view>

#include "absl/status/statusor.h"
#include "bedrock/fd.h"

namespace fusewire {

absl::StatusOr<bedrock::FileDescriptor> OpenDevice();

// Mounts the file system of `device` at a new directory, which it returns.
// `options` are more of mount(2)'s data.
absl::StatusOr<std::string> Mount(const bedrock::FileDescriptor &device,
                                  std::string_view options = "");

}  // namespace fusewire

#endif  // FUSEWIRE_GUEST_RING_MOUNT_H_
