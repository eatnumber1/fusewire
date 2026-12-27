// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/connection_end.h"

#include <fcntl.h>
#include <sys/mount.h>
#include <sys/poll.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/time/time.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/fusectl.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"

namespace fusewire {

absl::StatusOr<ConnectionAbort> ConnectionAbort::Open(uint32_t connection) {
  // Not bedrock::MountFusectl's, which is read-only.
  ABSL_ASSIGN_OR_RETURN(
      bedrock::FileDescriptor fusectl,
      bedrock::MountDetached(
          "fusectl", MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC),
      _ << "fusewire mounts fusectl for itself to end the FUSE connection");
  return OpenIn(fusectl, connection);
}

absl::StatusOr<ConnectionAbort> ConnectionAbort::OpenIn(
    const bedrock::FileDescriptor &fusectl, uint32_t connection) {
  ABSL_ASSIGN_OR_RETURN(
      bedrock::FileDescriptor file,
      bedrock::BackingOpenat(fusectl, absl::StrCat(connection, "/abort"),
                             O_WRONLY));
  return ConnectionAbort(std::move(file));
}

absl::Status ConnectionAbort::Abort() const {
  // The kernel looks at none of it (fs/fuse/control.c:fuse_conn_abort_write).
  constexpr std::string_view kAnything = "1";
  return bedrock::BackingWrite(file_, kAnything.data(), kAnything.size())
      .status();
}

absl::Status WaitForEnd(const bedrock::FileDescriptor &device,
                        const bedrock::FileDescriptor &stop,
                        const ConnectionAbort &abort) {
  // Of the device only POLLERR, which poll always reports: the connection's
  // end (fs/fuse/dev.c:fuse_dev_poll). Whoever reads its messages waits for
  // those.
  std::array<bedrock::syscalls::PollEntry, 2> fds = {
      {{.fd = device}, {.fd = stop, .events = POLLIN}}};
  while (true) {
    absl::StatusOr<int> ready =
        bedrock::syscalls::poll(fds, absl::InfiniteDuration());
    if (ready.ok()) break;
    // A signal with a handler that interrupts, such as SIGPIPE's.
    if (bedrock::StatusToErrno(ready.status()) != EINTR) return ready.status();
  }
  if (fds[0].revents != 0) return absl::OkStatus();
  return abort.Abort();
}

}  // namespace fusewire
