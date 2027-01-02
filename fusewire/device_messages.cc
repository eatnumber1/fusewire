// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/device_messages.h"

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <fcntl.h>
#include <liburing.h>
#include <sys/epoll.h>  // IWYU pragma: keep (EPOLLEXCLUSIVE)
#include <sys/poll.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/fd.h"
#include "bedrock/not_held.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/unforked_memory.h"
#include "fusewire/fuse_device.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/own_file.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/io.h"

namespace fusewire {
namespace {

// For the `!mutex_` of an annotation.
using bedrock::operator!;  // NOLINT(misc-unused-using-decls): clang needs it.

// chosen: what libfuse has too. The kernel wants room for the headers of a
// write beside its data (fs/fuse/dev.c:fuse_dev_do_read, Linux v6.18).
constexpr size_t kHeaderRoom = 4096;
// chosen: how many forgets a thread serves before its requests get a turn. They
// hardly wait for so few, and a turn costs little beside so many. The kernel
// has given 5,511 in one message (Linux 6.18.44, 4 threads, 2026-12-28).
constexpr size_t kForgetsInOneGo = 64;

// Lets the thread's other coroutines run.
co::Co<absl::Status> OthersRun() {
  absl::StatusOr<int> ran = co_await co::OnRing(
      "a turn of the ring",
      [](co::RingEntry &entry) { io_uring_prep_nop(&entry.sqe); },
      [] { return 0; });
  co_return ran.status();
}

// A kernel that has FUSE over io_uring has this poll too.
int OnlyInARing() { return -EOPNOTSUPP; }

// Whether a read of `device` has something to say now, its end included.
absl::StatusOr<bool> HasMessage(const bedrock::FileDescriptor &device) {
  ASSIGN_OR_RETURN(auto events, bedrock::syscalls::poll(device, POLLIN, 0));
  return events != 0;
}

// Answers a request that should have come to a ring, or its program would wait
// for ever. `reason` says what is wrong with it. `on_failure` is told if the
// program still waits: no reader returns it, since that may be another request,
// which would only be answered with it (AfterForgets).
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

// Moves the forgets of `lot`, at most kForgetsInOneGo, that are the server's
// to the front, and gives those. The server's own node is not the file
// system's: the kernel forgets it only when the watch that holds it could not
// be made. Here and not where the message is read, so that a thread does no
// more for a long one before others get a turn.
std::span<const dcfs::ForgetOne> WithoutOwnNode(
    std::span<dcfs::ForgetOne> lot) {
  size_t kept = 0;
  // A round for each that there may be, not that there are: of the latter
  // bounded_work_test finds no maximum.
  for (size_t i = 0; i < kForgetsInOneGo; ++i) {
    if (i < lot.size() && lot[i].nodeid != OwnFile::kNode) lot[kept++] = lot[i];
  }
  return lot.first(kept);
}

}  // namespace

// Says whether somebody has read a message and is not done with it.
class DeviceMessages::UnderWay {
 public:
  // Before the read: who then finds the device empty sees this.
  void Begin() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    begun_ = true;
  }
  void End() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl_nullable SharedEvent end;
    {
      absl::MutexLock lock(mutex_);
      begun_ = false;
      end.swap(end_);
    }
    if (end != nullptr) end->Set();
  }
  // Set by the End of what is under way. Null when nothing is.
  absl_nullable SharedEvent Current() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    // Mostly so. The lock would be written by each request that asks.
    if (!begun_) return nullptr;
    absl::MutexLock lock(mutex_);
    if (!begun_) return nullptr;
    // Shared for the reason at SharedEvent.
    if (end_ == nullptr) end_ = std::make_shared<co::Event>();
    return end_;
  }

 private:
  absl::Mutex mutex_;
  // Written under the lock.
  std::atomic<bool> begun_ = false;
  // Of what is under way, once somebody waits for it.
  absl_nullable SharedEvent end_ ABSL_GUARDED_BY(mutex_);
};

// On cache lines of its own, because its thread writes it for each message.
struct alignas(ABSL_CACHELINE_SIZE) DeviceMessages::Thread {
  explicit Thread(bedrock::UnforkedMemory of_its_own)
      : memory(std::move(of_its_own)) {}

  // A message is in it only until it is decoded, and nothing waits in between.
  bedrock::UnforkedMemory memory;
  // What Serve has, which may wait before it is done with it.
  UnderWay of_loop;
  // What a ServeThoseThere has. The thread's others wait for it before they
  // read, so it is one at a time.
  UnderWay of_request;
};

DeviceMessages::DeviceMessages(
    const bedrock::FileDescriptor &device, size_t payload_size,
    RequestServer &server,
    absl::AnyInvocable<void(uint64_t) const> on_interrupt,
    absl::AnyInvocable<void(const absl::Status &) const> on_failure)
    : device_(device),
      size_(payload_size + kHeaderRoom),
      server_(server),
      on_interrupt_(std::move(on_interrupt)),
      on_failure_(std::move(on_failure)) {}

DeviceMessages::~DeviceMessages() = default;

absl::Status DeviceMessages::Open(size_t threads) {
  threads_.reserve(threads);
  while (threads_.size() < threads) {
    ASSIGN_OR_RETURN(bedrock::UnforkedMemory memory,
                     bedrock::UnforkedMemory::OfSize(size_));
    threads_.push_back(std::make_unique<Thread>(std::move(memory)));
  }
  ASSIGN_OR_RETURN(int flags, bedrock::syscalls::fcntl<F_GETFL>(device_));
  return bedrock::syscalls::fcntl<F_SETFL>(device_, flags | O_NONBLOCK);
}

co::Co<absl::Status> DeviceMessages::Serve(size_t thread) {
  Thread &own = *threads_.at(thread);
  size_t served = 0;
  while (true) {
    own.of_loop.Begin();
    absl::StatusOr<bool> one = co_await ServeOne(own, own.of_loop, served);
    if (!one.ok()) co_return one.status();
    if (!*one) co_return absl::OkStatus();
  }
}

co::Co<absl::StatusOr<bool>> DeviceMessages::ServeOne(Thread &thread,
                                                      UnderWay &under_way,
                                                      size_t &served) {
  absl::Cleanup end = [&under_way] { under_way.End(); };
  absl::StatusOr<std::optional<std::vector<dcfs::ForgetOne>>> read =
      Read(thread);
  if (!read.ok()) co_return read.status();
  if (!read->has_value()) co_return false;
  std::span<dcfs::ForgetOne> forgets = **read;
  // One that has no forgets counts too.
  if (forgets.empty()) ++served;
  while (true) {
    auto lot =
        forgets.first(std::min(forgets.size(), kForgetsInOneGo - served));
    auto for_server = WithoutOwnNode(lot);
    if (!for_server.empty()) {
      // Shielded, as below.
      absl::Status told = co_await co::Shielded(server_.Forget(for_server));
      bedrock::LogIfFailed(told, "what follows a forget");
    }
    served += lot.size();
    forgets = forgets.subspan(lot.size());
    if (forgets.empty() && served < kForgetsInOneGo) co_return true;
    // Shielded, because nobody else has the rest of the forgets of a request
    // that is cancelled.
    absl::Status ran = co_await co::Shielded(OthersRun());
    if (!ran.ok()) co_return ran;
    served = 0;
    if (forgets.empty()) co_return true;
  }
}

co::Co<absl::Status> DeviceMessages::ServeThoseThere(size_t thread) {
  Thread &own = *threads_.at(thread);
  size_t served = 0;
  while (true) {
    // Mostly there is none. A read would find that too, but others that ask for
    // the forgets at the same time would see it under way and wait for it: 2.3
    // times as many stats were served without (4 CPUs, Linux 6.18.44).
    absl::StatusOr<bool> there = HasMessage(device_);
    if (!there.ok()) co_return there.status();
    if (!*there) break;
    if (SharedEvent end = own.of_request.Current()) {
      absl::Status ended = co_await end->Wait();
      if (!ended.ok()) co_return ended;
    } else {
      // Before the co_await, which may let another of the thread come here.
      own.of_request.Begin();
      absl::StatusOr<bool> one = co_await ServeOne(own, own.of_request, served);
      if (!one.ok()) co_return one.status();
    }
  }
  // Nobody reads one from before the call after this, but somebody may still
  // serve what was read before.
  co_return co_await ThoseUnderWayEnd();
}

co::Co<absl::Status> DeviceMessages::ThoseUnderWayEnd() const {
  size_t reader = 0;
  // Not in the condition of the loop: clang would merge the ways out of it, and
  // the proof that this does bounded work would see a loop without a co_await.
  SharedEvent end = NextUnderWay(reader);
  while (end != nullptr) {
    absl::Status ended = co_await end->Wait();
    if (!ended.ok()) co_return ended;
    end = NextUnderWay(reader);
  }
  co_return absl::OkStatus();
}

absl_nullable SharedEvent DeviceMessages::NextUnderWay(size_t &reader) const {
  // Each thread has two.
  while (reader < 2 * threads_.size()) {
    Thread &thread = *threads_[reader / 2];
    UnderWay &each = reader % 2 == 0 ? thread.of_loop : thread.of_request;
    ++reader;
    if (SharedEvent end = each.Current(); end != nullptr) {
      return end;
    }
  }
  return nullptr;
}

absl::StatusOr<std::optional<std::vector<dcfs::ForgetOne>>>
DeviceMessages::Read(Thread &thread) {
  absl::StatusOr<size_t> read = dcfs::ReadFuseDevice(device_, thread.memory);
  if (!read.ok()) {
    if (bedrock::StatusToErrno(read.status()) == EAGAIN) return std::nullopt;
    return read.status();
  }
  std::span<const char> message = thread.memory.bytes().first(*read);
  ASSIGN_OR_RETURN(dcfs::RequestHeader header,
                   dcfs::DecodeRequestHeader(message));
  std::vector<dcfs::ForgetOne> forgets;
  absl::StatusOr<dcfs::DecodedRequest> decoded =
      dcfs::DecodeDeviceMessage(message, dcfs::SessionState::kInitialized);
  if (!decoded.ok()) {
    Refuse(device_, header, decoded.status(), on_failure_);
  } else if (const auto *one =
                 std::get_if<dcfs::ForgetRequest>(&decoded->body)) {
    forgets.push_back({.nodeid = header.nodeid, .nlookup = one->nlookup});
  } else if (auto *batch =
                 std::get_if<dcfs::BatchForgetRequest>(&decoded->body)) {
    forgets = std::move(batch->forgets);
  } else if (const auto *interrupt =
                 std::get_if<dcfs::InterruptRequest>(&decoded->body)) {
    on_interrupt_(interrupt->target);
  } else {
    Refuse(device_, header,
           bedrock::ErrnoToStatus(EIO, "the request belongs on a ring"),
           on_failure_);
  }
  return forgets;
}

void DeviceReader::Continue(co::Io &io) {
  if (!serving_.has_value() && std::exchange(woken_, false)) {
    serving_.emplace(io, messages_, thread_);
    serving_->request.Start();
  }
  if (serving_.has_value()) {
    std::optional<absl::Status> &served = serving_->request.result();
    if (!served.has_value()) return;
    ended_ = *std::move(served);
    serving_.reset();
  }
  WaitAgain(io);
}

void DeviceReader::WaitAgain(co::Io &io) {
  if (ended_.ok() && !in_flight() && !woken_) Wait(io);
}

void DeviceReader::CancelWait(co::Io &io) {
  if (wait_.has_value()) io.Cancel(*wait_);
}

void DeviceReader::Wait(co::Io &io) {
  wait_.emplace(prepare_, OnlyInARing, finished_);
  if (std::optional<int> answered = io.Submit(*wait_)) Woken(*answered);
}

void DeviceReader::Prepare(co::RingEntry &entry) const {
  io_uring_prep_poll_add(&entry.sqe, -1, POLLIN | EPOLLEXCLUSIVE);
  entry.SetFd(device_);
}

void DeviceReader::Woken(int result) {
  wait_.reset();
  if (result == -ECANCELED) {
    // A message may have woken this first, and then no other thread: the poll's
    // entry has left the device's queue, but the answer is made later, and is
    // this one if a cancel came in between (io_uring/poll.c:io_poll_wake and
    // io_poll_check_events, Linux v6.18 and v7.3). A message from after this
    // look wakes another. If the look fails, a read says why.
    absl::StatusOr<bool> there = HasMessage(device_);
    woken_ = !there.ok() || *there;
  } else if (result < 0) {
    ended_ = bedrock::ErrnoToStatus(-result, "a poll of /dev/fuse");
  } else {
    woken_ = true;
  }
}

// No coroutine, so that a request costs no other than the server's.
[[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> AfterForgets::Serve(
    SlotRequest &slot) {
  if (queued_ != nullptr && server_.AfterQueued(slot)) {
    return ServeAfterQueued(slot);
  }
  if (server_.ForgetsFirst(slot)) return ServeAfter(slot);
  return server_.Serve(slot);
}

co::Co<absl::StatusOr<size_t>> AfterForgets::ServeAfter(SlotRequest &slot) {
  std::optional<QueuedFirst::Coming> coming;
  if (queued_ != nullptr) coming.emplace(*queued_);
  absl::Status served = co_await messages_.ServeThoseThere(thread_);
  // The server decides what a cancelled request still does: nobody sends again
  // the forget or the flush that it may be.
  if (!served.ok() && bedrock::StatusToErrno(served) != ECANCELED) {
    co_return served;
  }
  coming.reset();
  co_return co_await server_.Serve(slot);
}

co::Co<absl::StatusOr<size_t>> AfterForgets::ServeAfterQueued(
    SlotRequest &slot) {
  // It fails only if it is cancelled, and is served then too, as above.
  (co_await queued_->Wait()).IgnoreError();
  // The forgets from before it may have come since.
  if (server_.ForgetsFirst(slot)) co_return co_await ServeAfter(slot);
  co_return co_await server_.Serve(slot);
}

}  // namespace fusewire
