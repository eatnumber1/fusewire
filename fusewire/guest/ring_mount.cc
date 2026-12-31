// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/guest/ring_mount.h"

#include <fcntl.h>

#include <string>
#include <string_view>

#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/testonly/files.h"
#include "test/qemu/guest/guest.h"

namespace fusewire {

absl::StatusOr<bedrock::FileDescriptor> OpenDevice() {
  return bedrock::BackingOpenat(bedrock::DirFd::Cwd(), "/dev/fuse", O_RDWR);
}

absl::StatusOr<std::string> Mount(const bedrock::FileDescriptor &device,
                                  std::string_view options) {
  ASSIGN_OR_RETURN(std::string mountpoint,
                   bedrock::MakeTempDirectory(dcfs::TestTmp(), "ring"));
  std::string data = bedrock::FuseMountData(device);
  if (!options.empty()) absl::StrAppend(&data, ",", options);
  RETURN_IF_ERROR(
      bedrock::BackingMount("ring", mountpoint, "fuse", 0, data.c_str()));
  return mountpoint;
}

}  // namespace fusewire
