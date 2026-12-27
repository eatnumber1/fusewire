// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the kernel sends through /dev/fuse alone, although the requests of the
// connection come to a ring.
#ifndef FUSEWIRE_DEVICE_MESSAGES_H_
#define FUSEWIRE_DEVICE_MESSAGES_H_

#include <cstddef>
#include <cstdint>

#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "bedrock/fd.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"

namespace fusewire {

// Reads the messages of `device` for as long as the connection lasts, and tells
// `server` of the forgets. `on_interrupt` gets the `unique` of each request
// whose program a signal has interrupted, answered or not. One coroutine does
// this for a connection, once its FUSE_INIT is answered. `payload_size` is
// AnswerInit's.
//
// It makes the device non-blocking, waits for it through the ring, and then
// reads until nothing is left, with a wait now and then in which the thread's
// other coroutines run. Returns ENODEV or ECONNABORTED once the
// connection has ended.
co::Co<absl::Status> ServeDevice(
    const bedrock::FileDescriptor &device, size_t payload_size,
    RequestServer &server, absl::AnyInvocable<void(uint64_t)> on_interrupt);

}  // namespace fusewire

#endif  // FUSEWIRE_DEVICE_MESSAGES_H_
