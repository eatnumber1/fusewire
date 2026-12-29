// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/backing_file.h"

#include <linux/fuse.h>

#include <cstdint>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/blocking.h"
#include "bedrock/fd.h"
#include "bedrock/ioctl_fuse_backing_open.h"  // IWYU pragma: keep
#include "bedrock/status.h"

namespace fusewire {

absl::StatusOr<BackingFile> BackingFile::Of(
    const bedrock::FileDescriptor &device,
    const bedrock::FileDescriptor &file) {
  absl::StatusOr<int> id = bedrock::BlockOnPurpose(
      "the kernel only puts the open file into a table", [&] {
        return bedrock::BackingIoctl<FUSE_DEV_IOC_BACKING_OPEN>(device, file);
      });
  if (!id.ok()) return id.status();
  return BackingFile(device, *id);
}

BackingFile::~BackingFile() {
  if (id_ == 0) return;
  auto id = static_cast<uint32_t>(id_);
  absl::Status closed = bedrock::BlockOnPurpose(
      "the kernel only takes the open file out of a table", [&] {
        return bedrock::BackingIoctl<FUSE_DEV_IOC_BACKING_CLOSE>(device_, &id)
            .status();
      });
  bedrock::LogIfFailed(closed, "the end of a backing file");
}

}  // namespace fusewire
