// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the kernel sends through /dev/fuse alone, although the requests of the
// connection come to a ring.
#ifndef FUSEWIRE_DEVICE_MESSAGES_H_
#define FUSEWIRE_DEVICE_MESSAGES_H_

#include <cstddef>

#include "absl/status/status.h"
#include "bedrock/fd.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"

namespace fusewire {

// Reads the messages of `device` for as long as the connection lasts, and tells
// `server` of the forgets. One coroutine does this for a connection, once its
// FUSE_INIT is answered. `payload_size` is AnswerInit's.
//
// It makes the device non-blocking, waits for it through the ring, and then
// reads until nothing is left. Returns ENODEV or ECONNABORTED once the
// connection has ended.
co::Co<absl::Status> ServeDevice(const bedrock::FileDescriptor &device,
                                 size_t payload_size, RequestServer &server);

}  // namespace fusewire

#endif  // FUSEWIRE_DEVICE_MESSAGES_H_
