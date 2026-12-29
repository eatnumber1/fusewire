// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/ring_slot.h"

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <liburing/io_uring.h>
#include <linux/fuse.h>

#include <array>
#include <atomic>
#include <bit>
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
#include "bedrock/unforked_memory.h"
#include "fusewire/fuse_device.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/payload_pool.h"
#include "fusewire/ring_command.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/registered_buffer.h"

namespace fusewire {
namespace {

// Only a ring has these commands.
int NoRing() { return -EOPNOTSUPP; }

}  // namespace

SlotServer::~SlotServer() = default;
co::Co<absl::Status> RequestServer::Work() { co_return absl::OkStatus(); }
bool RequestServer::ForgetsFirst(const RingSlot &) const { return false; }

RingSlot::RingSlot(const bedrock::FileDescriptor &device, uint16_t queue,
                   size_t payload_size)
    : device_(device),
      queue_(queue),
      buffers_(std::make_unique<fuse_uring_req_header>()),
      own_payload_(bedrock::UnforkedMemory::OfSize(payload_size)) {
  if (own_payload_.ok()) payload_ = own_payload_->bytes();
}

RingSlot::RingSlot(const bedrock::FileDescriptor &device, uint16_t queue,
                   PayloadPool &pool, uint16_t place)
    : device_(device),
      queue_(queue),
      buffers_(std::make_unique<fuse_uring_req_header>()),
      own_payload_(bedrock::UnforkedMemory()),
      pool_(&pool),
      place_(place) {}

co::Co<absl::Status> RingSlot::Register() {
  if (!own_payload_.ok()) co_return own_payload_.status();
  // The kernel reads it when the entry is submitted.
  std::array<iovec, 2> buffers = {
      iovec{.iov_base = buffers_.get(), .iov_len = sizeof(*buffers_)},
      iovec{.iov_base = payload_.data(), .iov_len = payload_.size()}};
  absl::StatusOr<int> registered = co_await co::OnRing(
      "FUSE_IO_URING_CMD_REGISTER",
      [&](co::RingEntry &entry) {
        fuse_uring_cmd_req request = {};
        request.qid = queue_;
        request.ent_zero_copy_buf_index = place_;
        PrepareCommand(entry, device_, FUSE_IO_URING_CMD_REGISTER, request);
        entry.sqe.addr = reinterpret_cast<uintptr_t>(buffers.data());
        entry.sqe.len = buffers.size();
      },
      NoRing);
  if (!registered.ok()) co_return registered.status();
  TakeRequest();
  co_return absl::OkStatus();
}

co::Co<absl::Status> RingSlot::Serve(SlotServer &server) {
  absl::Status registered = co_await Register();
  if (!registered.ok()) co_return registered;
  while (true) {
    if (header_.opcode == FUSE_NOTIFY_REPLY) {
      PutReplyHeader(0, 0);
    } else {
      serving_.emplace();
      interrupted_ = false;
      absl::StatusOr<size_t> size =
          co_await co::Cancellable(*serving_, server.Serve(*this));
      serving_.reset();
      server.Served();
      PutReplyHeader(size);
    }
    absl::StatusOr<int> committed = co_await co::OnRing(
        "FUSE_IO_URING_CMD_COMMIT_AND_FETCH",
        [&](co::RingEntry &entry) { PrepareCommit(entry); }, NoRing);
    if (!committed.ok()) co_return committed.status();
    TakeRequest();
  }
}

void RingSlot::Interrupt(uint64_t unique) {
  if (!serving_.has_value() || header_.unique != unique) return;
  interrupted_ = true;
  serving_->Cancel();
}

bool RingSlot::Has(uint64_t unique) const {
  static_assert(offsetof(fuse_in_header, unique) ==
                offsetof(fuse_out_header, unique));
  auto &here = *reinterpret_cast<uint64_t *>(
      &buffers_->in_out[offsetof(fuse_in_header, unique)]);
  return std::atomic_ref(here).load(std::memory_order_relaxed) == unique;
}

void RingSlot::PutReplyHeader(const absl::StatusOr<size_t> &size) {
  if (size.ok()) {
    PutReplyHeader(0, *size);
    return;
  }
  int error = bedrock::StatusToErrno(size.status());
  // What a system call that a signal ends early answers (signal(7)).
  if (interrupted_ && error == ECANCELED) error = EINTR;
  PutReplyHeader(-error, 0);
}

void RingSlot::PutReplyHeader(int error, size_t size) {
  // The start of a fuse_out_header, whose `unique` is the request's. It is
  // there already, and another thread may read it (Has).
  std::array<uint32_t, 2> start = {
      static_cast<uint32_t>(sizeof(fuse_out_header) + size),
      static_cast<uint32_t>(error)};
  static_assert(sizeof(start) == offsetof(fuse_out_header, unique));
  bedrock::Store(buffers_->in_out, start);
  buffers_->ring_ent_in_out.payload_sz = static_cast<uint32_t>(size);
}

void RingSlot::PrepareCommit(co::RingEntry &entry) const {
  fuse_uring_cmd_req request = {};
  request.commit_id = buffers_->ring_ent_in_out.commit_id;
  request.qid = queue_;
  PrepareCommand(entry, device_, FUSE_IO_URING_CMD_COMMIT_AND_FETCH, request);
}

void RingSlot::TakeRequest() {
  header_ = bedrock::Load<fuse_in_header>(buffers_->in_out);
  if (pool_ != nullptr) {
    // A zero-copied read has no buffer, and says 0, which another request may
    // have. So does any other request that has neither a payload nor one in its
    // reply, so nothing is written there.
    payload_ = zero_copy() && header_.opcode == FUSE_READ
                   ? std::span<char>()
                   : pool_->At(buffers_->ring_ent_in_out.offset);
  }
  bedrock::KernelWrote(payload().data(), payload().size());
}

const absl::StatusOr<dcfs::DecodedRequest> &RingSlot::Decode() {
  auto header =
      std::bit_cast<std::array<char, sizeof(fuse_in_header)>>(header_);
  return decoded_.emplace(
      dcfs::DecodeRingRequest(header, op_header(), payload()));
}

std::optional<co::syscalls::RegisteredBuffer> RingSlot::pages() const {
  if (!zero_copy()) return std::nullopt;
  // The read says how much it wants (fuse_read_in), and its pages have as much.
  return co::syscalls::RegisteredBuffer{
      .place = place_,
      .size = header_.opcode == FUSE_READ
                  ? bedrock::Load<fuse_read_in>(buffers_->op_in).size
                  : buffers_->ring_ent_in_out.payload_sz};
}

absl::Status TakeWaitingRequest(const bedrock::FileDescriptor &device,
                                uint64_t node, uint64_t count) {
  // The kernel finds the reply's request by this number. Its own are even and
  // count up from 0 (fs/fuse/dev.c:fuse_get_unique_locked). It takes an odd one
  // for an interrupt's, and sets bit 63 in those that it sends again
  // (FUSE_UNIQUE_RESEND).
  constexpr uint64_t kFirst = uint64_t{1} << 62;
  // Of no bytes, so there is no data to send.
  fuse_notify_retrieve_out retrieve = {.notify_unique = kFirst + (2 * count),
                                       .nodeid = node,
                                       .offset = 0,
                                       .size = 0,
                                       .padding = 0};
  fuse_out_header header = {.len = sizeof(header) + sizeof(retrieve),
                            .error = FUSE_NOTIFY_RETRIEVE,
                            .unique = 0};
  std::array<iovec, 2> parts = {
      iovec{.iov_base = &header, .iov_len = sizeof(header)},
      iovec{.iov_base = &retrieve, .iov_len = sizeof(retrieve)}};
  return dcfs::WriteFuseDevice(device, parts);
}

}  // namespace fusewire
