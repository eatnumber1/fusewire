// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/refusal.h"

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>

#include <array>
#include <cerrno>

#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "fusewire/fuse_device.h"
#include "fusewire/fuse_wire.h"

namespace fusewire {

void Refuse(
    const bedrock::FileDescriptor &device, const dcfs::RequestHeader &header,
    const absl::Status &reason,
    const absl::AnyInvocable<void(const absl::Status &) const> &on_failure) {
  LOG(ERROR) << "/dev/fuse gave a message of opcode " << header.opcode
             << ", which is answered EIO if it awaits a reply: " << reason;
  if (!dcfs::AwaitsReply(header.opcode)) return;
  auto reply =
      dcfs::EncodeErrorReply(header.unique, dcfs::ReplyError::Of<EIO>());
  std::array<struct iovec, 1> parts = {
      iovec{.iov_base = reply.data(), .iov_len = reply.size()}};
  absl::Status sent = dcfs::WriteFuseDevice(device, parts);
  // ENOENT: the kernel has no such request any more. It has ended it, as it
  // does with all when the connection ends. After any other error the request
  // may be there still, such as ENOMEM for the page that has the answer
  // (fs/fuse/dev.c:fuse_dev_do_write, Linux v6.18).
  if (!sent.ok() && bedrock::StatusToErrno(sent) != ENOENT) on_failure(sent);
}

}  // namespace fusewire
