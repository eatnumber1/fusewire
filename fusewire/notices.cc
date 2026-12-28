// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/notices.h"

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>

#include <array>
#include <cerrno>
#include <cstdint>

#include "absl/status/status.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "fusewire/fuse_device.h"
#include "fusewire/fuse_wire.h"

namespace fusewire {

absl::Status DropAttributes(const bedrock::FileDescriptor &device,
                            uint64_t node) {
  // A negative offset is the attributes alone, and no data.
  // Pinned: FuseInvalInodeFactsTest.ANegativeOffsetDropsTheAttributesAlone
  constexpr int64_t kAttributesOnly = -1;
  auto notice = dcfs::EncodeInvalInode(node, kAttributesOnly, /*length=*/0);
  std::array<iovec, 1> parts = {
      iovec{.iov_base = notice.data(), .iov_len = notice.size()}};
  absl::Status sent = dcfs::WriteFuseDevice(device, parts);
  // The kernel has no such node.
  // Pinned: FuseInvalInodeFactsTest.AnInodeNotHeldIsEnoent
  if (bedrock::StatusToErrno(sent) == ENOENT) return absl::OkStatus();
  return sent;
}

absl::Status WakePollers(const bedrock::FileDescriptor &device,
                         uint64_t kernel_handle) {
  auto notice = dcfs::EncodePollWakeup(kernel_handle);
  std::array<iovec, 1> parts = {
      iovec{.iov_base = notice.data(), .iov_len = notice.size()}};
  return dcfs::WriteFuseDevice(device, parts);
}

}  // namespace fusewire
