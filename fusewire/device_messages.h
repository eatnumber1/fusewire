// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the kernel sends through /dev/fuse alone, although the requests of the
// connection come to a ring.
#ifndef FUSEWIRE_DEVICE_MESSAGES_H_
#define FUSEWIRE_DEVICE_MESSAGES_H_

#include <cstddef>
#include <cstdint>
#include <span>

#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/fd.h"
#include "bedrock/unforked_memory.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"

namespace fusewire {

// clang needs it for the `!mutex_` of an annotation.
using co::operator!;

// Reads the messages of `device` once its FUSE_INIT is answered, and tells
// `server` of the forgets. `on_interrupt` gets the `unique` of each request
// whose program a signal has interrupted, answered or not. It may be called on
// any thread that calls this, but not on two at once. `payload_size` is
// AnswerInit's. `device` and `server` outlive this.
class DeviceMessages {
 public:
  DeviceMessages(const bedrock::FileDescriptor &device, size_t payload_size,
                 RequestServer &server,
                 absl::AnyInvocable<void(uint64_t)> on_interrupt);
  DeviceMessages(const DeviceMessages &) = delete;
  DeviceMessages &operator=(const DeviceMessages &) = delete;
  DeviceMessages(DeviceMessages &&) = delete;
  DeviceMessages &operator=(DeviceMessages &&) = delete;
  ~DeviceMessages() = default;

  // Makes the device non-blocking and the memory for its messages, before
  // anything else here.
  absl::Status Open() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  // Serves the messages for as long as the connection lasts. One coroutine does
  // this for a connection. It waits for the device through the ring, and then
  // reads until nothing is left, with a wait now and then in which the thread's
  // other coroutines run. Returns ENODEV or ECONNABORTED once the connection
  // has ended.
  co::Co<absl::Status> Serve() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  // Serves the messages that are there now, on the caller's thread. When it
  // returns, the server has been told of every forget that the kernel queued
  // before the call. Fails when the device cannot be read.
  absl::Status ServeThoseThere() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

 private:
  // Whether there was a message, which it has then served.
  absl::StatusOr<bool> ServeOne() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  absl::Status Take(std::span<const char> message)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  const bedrock::FileDescriptor &device_;
  const size_t size_;
  RequestServer &server_;
  // Held from the read of a message until it is served, so that who finds the
  // device empty knows that all before are served.
  absl::Mutex mutex_;
  // None before Open.
  bedrock::UnforkedMemory memory_ ABSL_GUARDED_BY(mutex_);
  absl::AnyInvocable<void(uint64_t)> on_interrupt_ ABSL_GUARDED_BY(mutex_);
};

// `server`, whose requests come after the forgets when it wants that
// (RequestServer::ForgetsFirst). `server` and `messages` outlive this.
class AfterForgets final : public RequestServer {
 public:
  AfterForgets(RequestServer &server, DeviceMessages &messages)
      : server_(server), messages_(messages) {}
  AfterForgets(const AfterForgets &) = delete;
  AfterForgets &operator=(const AfterForgets &) = delete;
  AfterForgets(AfterForgets &&) = delete;
  AfterForgets &operator=(AfterForgets &&) = delete;
  ~AfterForgets() override = default;

  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> Serve(
      RingSlot &slot) override;
  void Forget(std::span<const dcfs::ForgetOne> forgets) override {
    server_.Forget(forgets);
  }

 private:
  RequestServer &server_;
  DeviceMessages &messages_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_DEVICE_MESSAGES_H_
