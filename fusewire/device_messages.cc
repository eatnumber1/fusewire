// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/device_messages.h"

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <fcntl.h>
#include <liburing.h>
#include <sys/poll.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <variant>

#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "fusewire/fuse_device.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"
#include "ringwork/io.h"

namespace fusewire {
namespace {

// chosen: what libfuse has too. The kernel wants room for the headers of a
// write beside its data (fs/fuse/dev.c:fuse_dev_do_read, Linux v6.18).
constexpr size_t kHeaderRoom = 4096;
// chosen: few enough that the requests of the same thread hardly wait, and
// enough that a wait on the ring for each lot costs little.
constexpr int kMessagesInOneGo = 16;

absl::Status SetNonBlocking(const bedrock::FileDescriptor &device) {
  ABSL_ASSIGN_OR_RETURN(int flags, bedrock::syscalls::fcntl<F_GETFL>(device));
  return bedrock::syscalls::fcntl<F_SETFL>(device, flags | O_NONBLOCK);
}

// Waits until a read of `device` has something to say, its end included.
co::Co<absl::Status> Readable(const bedrock::FileDescriptor &device) {
  absl::StatusOr<int> ready = co_await co::OnRing(
      "a poll of /dev/fuse",
      [&](co::RingEntry &entry) {
        io_uring_prep_poll_add(&entry.sqe, -1, POLLIN);
        entry.SetFd(device);
      },
      [&] {
        auto events = bedrock::syscalls::poll(device, POLLIN, -1);
        return events.ok() ? int{*events}
                           : -bedrock::StatusToErrno(events.status());
      });
  co_return ready.status();
}

// Answers a request that should have come to a ring, or its program would wait
// for ever. `reason` says what is wrong with it.
void Refuse(const bedrock::FileDescriptor &device,
            const dcfs::RequestHeader &header, const absl::Status &reason) {
  LOG(ERROR) << "/dev/fuse gave a message of opcode " << header.opcode
             << ", which is answered EIO if it awaits a reply: " << reason;
  if (!dcfs::AwaitsReply(header.opcode)) return;
  auto reply =
      dcfs::EncodeErrorReply(header.unique, dcfs::ReplyError::Of<EIO>());
  std::array<struct iovec, 1> parts = {
      iovec{.iov_base = reply.data(), .iov_len = reply.size()}};
  bedrock::LogIfFailed(dcfs::WriteFuseDevice(device, parts),
                       "the answer to a request of /dev/fuse");
}

absl::Status Take(const bedrock::FileDescriptor &device,
                  std::span<const char> message, RequestServer &server,
                  absl::AnyInvocable<void(uint64_t)> &on_interrupt) {
  ABSL_ASSIGN_OR_RETURN(dcfs::RequestHeader header,
                        dcfs::DecodeRequestHeader(message));
  absl::StatusOr<dcfs::DecodedRequest> decoded =
      dcfs::DecodeDeviceMessage(message, dcfs::SessionState::kInitialized);
  if (!decoded.ok()) {
    Refuse(device, header, decoded.status());
    return absl::OkStatus();
  }
  if (const auto *one = std::get_if<dcfs::ForgetRequest>(&decoded->body)) {
    dcfs::ForgetOne forget = {.nodeid = header.nodeid, .nlookup = one->nlookup};
    server.Forget(bedrock::SpanOf(&forget, 1));
  } else if (const auto *batch =
                 std::get_if<dcfs::BatchForgetRequest>(&decoded->body)) {
    server.Forget(batch->forgets);
  } else if (const auto *interrupt =
                 std::get_if<dcfs::InterruptRequest>(&decoded->body)) {
    on_interrupt(interrupt->target);
  } else {
    Refuse(device, header,
           bedrock::ErrnoToStatus(EIO, "the request belongs on a ring"));
  }
  return absl::OkStatus();
}

}  // namespace

co::Co<absl::Status> ServeDevice(
    const bedrock::FileDescriptor &device, size_t payload_size,
    RequestServer &server, absl::AnyInvocable<void(uint64_t)> on_interrupt) {
  absl::Status status = SetNonBlocking(device);
  size_t size = payload_size + kHeaderRoom;
  // Not zeroed: memory comes with its use, and a forget is small.
  auto memory = std::make_unique_for_overwrite<char[]>(size);
  std::span<char> buffer = bedrock::SpanOf(memory.get(), size);
  int taken = 0;
  while (status.ok()) {
    if (taken == kMessagesInOneGo) {
      // Ends at once if there are more, and lets the thread's others run.
      status = co_await Readable(device);
      taken = 0;
      continue;
    }
    absl::StatusOr<size_t> read = dcfs::ReadFuseDevice(device, buffer);
    if (read.ok()) {
      status = Take(device, buffer.first(*read), server, on_interrupt);
      ++taken;
    } else if (bedrock::StatusToErrno(read.status()) == EAGAIN) {
      status = co_await Readable(device);
      taken = 0;
    } else {
      status = read.status();
    }
  }
  co_return status;
}

}  // namespace fusewire
