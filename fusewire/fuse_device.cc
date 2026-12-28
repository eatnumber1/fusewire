// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/fuse_device.h"

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>

#include <cstddef>
#include <span>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/unforked_memory.h"

namespace dcfs {

absl::Status WriteFuseDevice(const FileDescriptor &device,
                             std::span<const struct iovec> parts) {
  return BackingWritev(device, parts.data(), static_cast<int>(parts.size()))
      .status();
}

absl::StatusOr<size_t> ReadFuseDevice(const FileDescriptor &device,
                                      UnforkedMemory &buffer) {
  std::span<char> bytes = buffer.bytes();
  return BackingRead(device, bytes.data(), bytes.size());
}

}  // namespace dcfs
