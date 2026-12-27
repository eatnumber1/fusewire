// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/ring_slot.h"

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <liburing.h>
#include <liburing/io_uring.h>
#include <linux/fuse.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/msan.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "ringwork/co.h"
#include "ringwork/io.h"

namespace fusewire {
namespace {

// Makes `entry` the command `operation` of the FUSE device. `commit_id` names
// the request that a reply is to.
void PrepareCommand(co::RingEntry &entry, const bedrock::FileDescriptor &device,
                    fuse_uring_cmd operation, uint16_t queue,
                    uint64_t commit_id) {
  io_uring_prep_rw(IORING_OP_URING_CMD, &entry.sqe, -1, nullptr, 0, 0);
  entry.SetFd(device);
  entry.sqe.cmd_op = operation;
  fuse_uring_cmd_req request = {};
  request.commit_id = commit_id;
  request.qid = queue;
  std::ranges::copy(std::as_bytes(bedrock::SpanOf(&request, 1)),
                    entry.command().begin());
}

// Only a ring has these commands.
int NoRing() { return -EOPNOTSUPP; }

}  // namespace

RequestServer::~RequestServer() = default;

RingSlot::RingSlot(const bedrock::FileDescriptor &device, uint16_t queue,
                   size_t payload_size)
    : device_(device),
      queue_(queue),
      payload_size_(payload_size),
      buffers_(std::make_unique<fuse_uring_req_header>()),
      payload_(std::make_unique_for_overwrite<char[]>(payload_size)) {}

co::Co<absl::Status> RingSlot::Register() {
  // The kernel reads it when the entry is submitted.
  std::array<iovec, 2> buffers = {
      iovec{.iov_base = buffers_.get(), .iov_len = sizeof(*buffers_)},
      iovec{.iov_base = payload_.get(), .iov_len = payload_size_}};
  absl::StatusOr<int> registered = co_await co::OnRing(
      "FUSE_IO_URING_CMD_REGISTER",
      [&](co::RingEntry &entry) {
        PrepareCommand(entry, device_, FUSE_IO_URING_CMD_REGISTER, queue_, 0);
        entry.sqe.addr = reinterpret_cast<uintptr_t>(buffers.data());
        entry.sqe.len = buffers.size();
      },
      NoRing);
  if (!registered.ok()) co_return registered.status();
  TakeRequest();
  co_return absl::OkStatus();
}

co::Co<absl::Status> RingSlot::Reply(size_t size) {
  co_return co_await Commit(0, size);
}

co::Co<absl::Status> RingSlot::ReplyErrno(int error) {
  co_return co_await Commit(-error, 0);
}

co::Co<absl::Status> RingSlot::Serve(RequestServer &server) {
  absl::Status next = co_await Register();
  while (next.ok()) {
    serving_.emplace();
    interrupted_ = false;
    absl::StatusOr<size_t> size =
        co_await co::Cancellable(*serving_, server.Serve(*this));
    serving_.reset();
    if (size.ok()) {
      next = co_await Reply(*size);
    } else {
      int error = bedrock::StatusToErrno(size.status());
      // What a system call that a signal ends early answers (signal(7)).
      if (interrupted_ && error == ECANCELED) error = EINTR;
      next = co_await ReplyErrno(error);
    }
  }
  co_return next;
}

void RingSlot::Interrupt(uint64_t unique) {
  if (!serving_.has_value() || header_.unique != unique) return;
  interrupted_ = true;
  serving_->Cancel();
}

co::Co<absl::Status> RingSlot::Commit(int error, size_t size) {
  fuse_out_header header = {.len = static_cast<uint32_t>(sizeof(header) + size),
                            .error = error,
                            .unique = header_.unique};
  bedrock::Store(buffers_->in_out, header);
  buffers_->ring_ent_in_out.payload_sz = static_cast<uint32_t>(size);
  uint64_t commit_id = buffers_->ring_ent_in_out.commit_id;
  absl::StatusOr<int> committed = co_await co::OnRing(
      "FUSE_IO_URING_CMD_COMMIT_AND_FETCH",
      [&](co::RingEntry &entry) {
        PrepareCommand(entry, device_, FUSE_IO_URING_CMD_COMMIT_AND_FETCH,
                       queue_, commit_id);
      },
      NoRing);
  if (!committed.ok()) co_return committed.status();
  TakeRequest();
  co_return absl::OkStatus();
}

void RingSlot::TakeRequest() {
  header_ = bedrock::Load<fuse_in_header>(buffers_->in_out);
  bedrock::KernelWrote(payload_.get(), buffers_->ring_ent_in_out.payload_sz);
}

}  // namespace fusewire
