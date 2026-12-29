// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The end of a connection that a ring serves. Closing /dev/fuse does not end
// it: each slot that the kernel holds keeps the device open.
#ifndef FUSEWIRE_CONNECTION_END_H_
#define FUSEWIRE_CONNECTION_END_H_

#include <cstdint>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"

namespace fusewire {

// Ends one connection, by the `abort` file that fusectl has for it: every
// request then fails, and so does every slot, with ENOTCONN.
class ConnectionAbort {
 public:
  // For the mount whose device has the minor `connection`. It mounts fusectl
  // for itself, attached nowhere, so what is at /sys does not matter. That
  // needs CAP_SYS_ADMIN in the initial user namespace.
  static absl::StatusOr<ConnectionAbort> Open(uint32_t connection);
  // The same, in the directory `fusectl`.
  static absl::StatusOr<ConnectionAbort> OpenIn(
      const bedrock::FileDescriptor &fusectl, uint32_t connection);

  // Any thread may call it, a ring's too, and more than once. OK also after
  // the connection has ended.
  absl::Status Abort() const;

 private:
  explicit ConnectionAbort(bedrock::FileDescriptor file)
      : file_(std::move(file)) {}

  bedrock::FileDescriptor file_;
};

// Waits until `ended` is readable, which says that the connection has ended
// (RingServer::ended). Ends the connection itself, with `abort`, once `stop` is
// readable, which it does not read: a signalfd's signal stays pending. Fails,
// with the connection perhaps alive, when it cannot wait or cannot end it.
absl::Status WaitForEnd(const bedrock::FileDescriptor &ended,
                        const bedrock::FileDescriptor &stop,
                        const ConnectionAbort &abort);

}  // namespace fusewire

#endif  // FUSEWIRE_CONNECTION_END_H_
