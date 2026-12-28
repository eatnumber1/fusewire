// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the kernel sends through /dev/fuse alone, although the requests of the
// connection come to a ring.
#ifndef FUSEWIRE_DEVICE_MESSAGES_H_
#define FUSEWIRE_DEVICE_MESSAGES_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"
#include "ringwork/event.h"

namespace fusewire {

// Shared by those that wait for it and the one that sets it: a waiter may go on
// before Set has returned, or be cancelled before it, so nobody can say which
// ends last.
using SharedEvent = std::shared_ptr<co::Event>;

// Reads the messages of `device` once its FUSE_INIT is answered, and tells
// `server` of the forgets. `on_interrupt` gets the `unique` of each request
// whose program a signal has interrupted, answered or not. Each thread that
// serves the connection reads: the kernel gives a message to one of them, and
// wakes one for it. So both are called on all of the threads, also at once.
// `payload_size` is AnswerInit's. `device` and `server` outlive this.
class DeviceMessages {
 public:
  DeviceMessages(const bedrock::FileDescriptor &device, size_t payload_size,
                 RequestServer &server,
                 absl::AnyInvocable<void(uint64_t) const> on_interrupt);
  DeviceMessages(const DeviceMessages &) = delete;
  DeviceMessages &operator=(const DeviceMessages &) = delete;
  DeviceMessages(DeviceMessages &&) = delete;
  DeviceMessages &operator=(DeviceMessages &&) = delete;
  ~DeviceMessages();

  // Makes the device non-blocking and the memory for its messages, before
  // anything else here. `threads` is how many use this. Each has a number of
  // its own below that, its `thread` below.
  absl::Status Open(size_t threads);

  // Serves messages for as long as the connection lasts. One coroutine does
  // this for a thread. It waits for the device through the ring, and lets the
  // thread's other coroutines run between a few messages, or parts of a large
  // one. Returns ENODEV or ECONNABORTED once the connection has ended.
  co::Co<absl::Status> Serve(size_t thread);

  // Returns when the server has been told of every forget that the kernel
  // queued before the call. It serves those that nobody has read, and waits for
  // the threads that serve others. Fails when the device cannot be read.
  co::Co<absl::Status> ServeThoseThere(size_t thread);

 private:
  class UnderWay;
  // What one thread reads with.
  struct Thread;

  // Reads one message and does what it says, but for its forgets, which are
  // returned. None when the device has no message.
  absl::StatusOr<std::optional<std::vector<dcfs::ForgetOne>>> Read(
      Thread &thread);
  // Serves one message, if the device still has one, and ends `under_way`,
  // which the caller has begun. `served` counts since the thread's other
  // coroutines ran, and they run between a few forgets. False when the device
  // has no message.
  co::Co<absl::StatusOr<bool>> ServeOne(Thread &thread, UnderWay &under_way,
                                        size_t &served);
  // Waits for the messages that threads have read and not served yet.
  co::Co<absl::Status> ThoseUnderWayEnd() const;
  // What ends when a thread is done with the message that it has read, for the
  // first one from number `reader` on that has one. `reader` is then the number
  // after it. Null when no more has one.
  // Not in line, because work.txt names it.
  ABSL_ATTRIBUTE_NOINLINE absl_nullable SharedEvent
  NextUnderWay(size_t &reader) const;

  const bedrock::FileDescriptor &device_;
  const size_t size_;
  RequestServer &server_;
  const absl::AnyInvocable<void(uint64_t) const> on_interrupt_;
  // Set by Open.
  std::vector<absl_nonnull std::unique_ptr<Thread>> threads_;
};

// `server`, whose requests come after the forgets when it wants that
// (RequestServer::ForgetsFirst). `thread` is the number that the thread of the
// requests has in `messages`. `server` and `messages` outlive this.
class AfterForgets final : public SlotServer {
 public:
  AfterForgets(RequestServer &server, DeviceMessages &messages, size_t thread)
      : server_(server), messages_(messages), thread_(thread) {}
  AfterForgets(const AfterForgets &) = delete;
  AfterForgets &operator=(const AfterForgets &) = delete;
  AfterForgets(AfterForgets &&) = delete;
  AfterForgets &operator=(AfterForgets &&) = delete;
  ~AfterForgets() override = default;

  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> Serve(
      RingSlot &slot) override;

 private:
  co::Co<absl::StatusOr<size_t>> ServeAfter(RingSlot &slot);

  RequestServer &server_;
  DeviceMessages &messages_;
  const size_t thread_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_DEVICE_MESSAGES_H_
