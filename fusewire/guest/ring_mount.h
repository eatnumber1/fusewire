// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A mount of a FUSE device, for the tests that serve it with a ring.
#ifndef FUSEWIRE_GUEST_RING_MOUNT_H_
#define FUSEWIRE_GUEST_RING_MOUNT_H_

#include <string>

#include "absl/status/statusor.h"
#include "bedrock/fd.h"

namespace fusewire {

absl::StatusOr<bedrock::FileDescriptor> OpenDevice();

// Mounts the file system of `device` at a new directory, which it returns.
absl::StatusOr<std::string> Mount(const bedrock::FileDescriptor &device);

}  // namespace fusewire

#endif  // FUSEWIRE_GUEST_RING_MOUNT_H_
