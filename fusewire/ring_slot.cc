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
#include <utility>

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
SlotOwner::~SlotOwner() = default;
co::Co<absl::Status> RequestServer::Work() { co_return absl::OkStatus(); }
bool RequestServer::ForgetsFirst(const SlotRequest &) const { return false; }

bool RequestServer::AfterQueued(const SlotRequest &) const { return false; }

SlotRequest::SlotRequest(uint16_t place)
    : buffers_(std::make_unique<fuse_uring_req_header>()), place_(place) {}

RingSlot::RingSlot(const bedrock::FileDescriptor &device, uint16_t queue,
                   size_t payload_size, SlotOwner &owner)
    : SlotRequest(0),
      device_(device),
      queue_(queue),
      own_payload_(bedrock::UnforkedMemory::OfSize(payload_size)),
      owner_(owner) {
  if (own_payload_.ok()) payload_ = own_payload_->bytes();
}

RingSlot::RingSlot(const bedrock::FileDescriptor &device, uint16_t queue,
                   PayloadPool &pool, uint16_t place, SlotOwner &owner)
    : SlotRequest(place),
      device_(device),
      queue_(queue),
      own_payload_(bedrock::UnforkedMemory()),
      pool_(&pool),
      owner_(owner) {}

void RingSlot::Fetch(co::Io &io) {
  if (!own_payload_.ok()) {
    owner_.Fetched(*this, own_payload_.status());
    return;
  }
  command_.emplace(prepare_, NoRing, finish_);
  if (std::optional<int> answered = io.Submit(*command_)) Finished(*answered);
}

void RingSlot::PrepareEntry(co::RingEntry &entry) {
  fuse_uring_cmd_req request = {};
  request.qid = queue_;
  if (registered_) {
    request.commit_id = buffers_->ring_ent_in_out.commit_id;
    PrepareCommand(entry, device_, FUSE_IO_URING_CMD_COMMIT_AND_FETCH, request);
    return;
  }
  request.ent_zero_copy_buf_index = place_;
  PrepareCommand(entry, device_, FUSE_IO_URING_CMD_REGISTER, request);
  registration_ = {
      iovec{.iov_base = buffers_.get(), .iov_len = sizeof(*buffers_)},
      iovec{.iov_base = payload_.data(), .iov_len = payload_.size()}};
  entry.sqe.addr = reinterpret_cast<uintptr_t>(registration_.data());
  entry.sqe.len = static_cast<uint32_t>(registration_.size());
}

void RingSlot::Finished(int result) {
  if (result < 0) {
    owner_.Fetched(
        *this, bedrock::ErrnoToStatus(
                   -result, registered_ ? "FUSE_IO_URING_CMD_COMMIT_AND_FETCH"
                                        : "FUSE_IO_URING_CMD_REGISTER"));
    return;
  }
  registered_ = true;
  TakeRequest();
  owner_.Fetched(*this, absl::OkStatus());
}

void RingSlot::Start(co::Io &io, SlotServer &server) {
  if (header_.opcode == FUSE_NOTIFY_REPLY) return;
  serving_.emplace(io, server, *this);
  if (interrupted_) serving_->request.Cancel();
  serving_->request.Start();
}

bool RingSlot::TakeReply() {
  if (!unanswered_) return false;
  if (header_.opcode == FUSE_NOTIFY_REPLY) {
    PutReplyHeader(0, 0);
  } else {
    if (!serving_.has_value()) return false;
    std::optional<absl::StatusOr<size_t>> &result = serving_->request.result();
    if (!result.has_value()) return false;
    absl::StatusOr<size_t> size = *std::move(result);
    serving_.reset();
    PutReplyHeader(size);
  }
  unanswered_ = false;
  return true;
}

void RingSlot::Interrupt(uint64_t unique) {
  if (!unanswered_ || header_.unique != unique) return;
  interrupted_ = true;
  if (serving_.has_value()) serving_->request.Cancel();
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
  unanswered_ = true;
  interrupted_ = false;
}

const absl::StatusOr<dcfs::DecodedRequest> &SlotRequest::Decode() {
  auto header =
      std::bit_cast<std::array<char, sizeof(fuse_in_header)>>(header_);
  return decoded_.emplace(
      dcfs::DecodeRingRequest(header, op_header(), payload()));
}

std::optional<co::syscalls::RegisteredBuffer> SlotRequest::pages() const {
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
