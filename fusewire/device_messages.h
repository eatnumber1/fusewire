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
#include "fusewire/queued_first.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/io.h"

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
// `on_failure` gets why a program waits for ever for a request that came here:
// it ends the connection. It is called in the same way.
// `payload_size` is AnswerInit's. `device` and `server` outlive this.
class DeviceMessages {
 public:
  DeviceMessages(
      const bedrock::FileDescriptor &device, size_t payload_size,
      RequestServer &server,
      absl::AnyInvocable<void(uint64_t) const> on_interrupt,
      absl::AnyInvocable<void(const absl::Status &) const> on_failure);
  DeviceMessages(const DeviceMessages &) = delete;
  DeviceMessages &operator=(const DeviceMessages &) = delete;
  DeviceMessages(DeviceMessages &&) = delete;
  DeviceMessages &operator=(DeviceMessages &&) = delete;
  ~DeviceMessages();

  // Makes the device non-blocking and the memory for its messages, before
  // anything else here. `threads` is how many use this. Each has a number of
  // its own below that, its `thread` below.
  absl::Status Open(size_t threads);

  // Serves the messages that are there, and returns once there is none:
  // DeviceReader waits for the next. One coroutine at a time does this
  // for a thread. It lets the thread's other coroutines run between a few
  // messages, or parts of a large one. Returns ENODEV or ECONNABORTED once the
  // connection has ended.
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
  const absl::AnyInvocable<void(const absl::Status &) const> on_failure_;
  // Set by Open.
  std::vector<absl_nonnull std::unique_ptr<Thread>> threads_;
};

// Reads the messages for one thread, and waits for more in between. The kernel
// wakes one of the threads that wait for a message, and all for the
// connection's end. So a thread that is to block for long first cancels its
// wait, or a message might wake no other.
//
// No coroutine waits for the kernel here, so that the wait can end while one
// runs.
class DeviceReader {
 public:
  // `messages` are those of `device`, and `thread` is the thread's number
  // there. Both outlive this.
  DeviceReader(const bedrock::FileDescriptor &device, DeviceMessages &messages,
               size_t thread)
      : device_(device), messages_(messages), thread_(thread) {}
  DeviceReader(const DeviceReader &) = delete;
  DeviceReader &operator=(const DeviceReader &) = delete;
  DeviceReader(DeviceReader &&) = delete;
  DeviceReader &operator=(DeviceReader &&) = delete;
  // Nothing is in flight by now.
  ~DeviceReader() = default;

  // Does what there is to do: serves the messages if the wait has ended, and
  // waits again once they are served. First, and then each time that the thread
  // has run `io`, which outlives what is in flight. Not from a coroutine.
  void Continue(co::Io &io);
  // Waits, if it does not and has nothing to read or serve. Before the thread
  // runs `io` again, if it may have cancelled the wait since Continue: with no
  // thread that waits, nobody would read the next message.
  void WaitAgain(co::Io &io);
  // Has the wait end soon, if it waits. `io` is that of Continue. The next
  // Continue or WaitAgain waits again.
  void CancelWait(co::Io &io);
  // Whether it waits. One that was cancelled does until `io` has run.
  bool waits() const { return wait_.has_value(); }
  // Whether the wait has ended, by itself or cancelled, with a message there
  // that Continue has yet to read. The kernel may have woken no other thread
  // for it. So if this one is not to call Continue soon, another has to read.
  // Not while it serves: then it reads on by itself.
  bool woken() const { return woken_ && !serves(); }
  // Has the next Continue read, whether or not the wait has ended: another
  // thread left a message to this one.
  void ReadNext() { woken_ = ended_.ok(); }
  // Leaves the message of woken() to another thread.
  void LeaveToOthers() { woken_ = false; }
  // Whether it serves messages.
  bool serves() const { return serving_.has_value(); }
  // Whether it waits or serves messages.
  bool in_flight() const { return waits() || serves(); }
  // What ended it for good: what the wait failed with, or
  // DeviceMessages::Serve. OK while it goes on.
  const absl::Status &ended() const { return ended_; }

 private:
  struct Serving {
    Serving(co::Io &io, DeviceMessages &messages, size_t thread)
        : request(io, messages.Serve(thread)) {}

    co::Request<absl::Status> request;
  };

  void Wait(co::Io &io);
  // Writes the entry of the poll.
  void Prepare(co::RingEntry &entry) const;
  // Takes the answer to the poll.
  void Woken(int result);

  const bedrock::FileDescriptor &device_;
  DeviceMessages &messages_;
  const size_t thread_;
  // What `wait_` refers to.
  absl::AnyInvocable<void(co::RingEntry &)> prepare_ =
      [this](co::RingEntry &entry) { Prepare(entry); };
  absl::AnyInvocable<void(int)> finished_ = [this](int result) {
    Woken(result);
  };
  // The poll that is in flight. Made anew for each: an Io takes one once.
  std::optional<co::FunctionOperation> wait_;
  bool woken_ = false;
  std::optional<Serving> serving_;
  absl::Status ended_;
};

// `server`, whose requests come after the forgets when it wants that
// (RequestServer::ForgetsFirst), and after the requests before them
// (RequestServer::AfterQueued), if `queued` is not null. `thread` is the number
// that the thread of the requests has in `messages`. The others outlive this.
class AfterForgets final : public SlotServer {
 public:
  AfterForgets(RequestServer &server, DeviceMessages &messages, size_t thread,
               QueuedFirst *absl_nullable queued = nullptr)
      : server_(server),
        messages_(messages),
        thread_(thread),
        queued_(queued) {}
  AfterForgets(const AfterForgets &) = delete;
  AfterForgets &operator=(const AfterForgets &) = delete;
  AfterForgets(AfterForgets &&) = delete;
  AfterForgets &operator=(AfterForgets &&) = delete;
  ~AfterForgets() override = default;

  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> Serve(
      SlotRequest &slot) override;

 private:
  co::Co<absl::StatusOr<size_t>> ServeAfter(SlotRequest &slot);
  co::Co<absl::StatusOr<size_t>> ServeAfterQueued(SlotRequest &slot);

  RequestServer &server_;
  DeviceMessages &messages_;
  const size_t thread_;
  QueuedFirst *const absl_nullable queued_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_DEVICE_MESSAGES_H_
