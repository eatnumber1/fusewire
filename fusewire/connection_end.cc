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
  ASSIGN_OR_RETURN(
      bedrock::FileDescriptor fusectl,
      bedrock::MountDetached(
          "fusectl", MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC),
      _ << "fusewire mounts fusectl for itself to end the FUSE connection");
  return OpenIn(fusectl, connection);
}

absl::StatusOr<ConnectionAbort> ConnectionAbort::OpenIn(
    const bedrock::FileDescriptor &fusectl, uint32_t connection) {
  ASSIGN_OR_RETURN(bedrock::FileDescriptor file,
                   bedrock::BackingOpenat(
                       fusectl, absl::StrCat(connection, "/abort"), O_WRONLY));
  return ConnectionAbort(std::move(file));
}

absl::Status ConnectionAbort::Abort() const {
  // The kernel looks at none of it (fs/fuse/control.c:fuse_conn_abort_write).
  constexpr std::string_view kAnything = "1";
  return bedrock::BackingWrite(file_, kAnything.data(), kAnything.size())
      .status();
}

absl::StatusOr<EndedBy> WaitForEnd(const bedrock::FileDescriptor &ended,
                                   const bedrock::FileDescriptor &stop,
                                   const ConnectionAbort &abort) {
  std::array<bedrock::syscalls::PollEntry, 2> fds = {
      {{.fd = ended, .events = POLLIN}, {.fd = stop, .events = POLLIN}}};
  while (true) {
    absl::StatusOr<int> ready =
        bedrock::syscalls::poll(fds, absl::InfiniteDuration());
    if (ready.ok()) break;
    // A signal with a handler that interrupts, such as SIGPIPE's.
    if (bedrock::StatusToErrno(ready.status()) != EINTR) return ready.status();
  }
  if (fds[0].revents != 0) return EndedBy::kOthers;
  RETURN_IF_ERROR(abort.Abort());
  return EndedBy::kStop;
}

}  // namespace fusewire
