// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What slot_fetched.txt, slot_replies.txt and slot_commits.txt prove of one
// RingSlot: that a request which the kernel puts there is there until its reply
// is made, that the reply is made once and under the request's own numbers, and
// that the next command gives the kernel that reply. While `unanswered_` is set
// the slot has the right to it: each claim makes that right from the field, and
// uses it by the field again.
#include <bits/types/struct_iovec.h>
#include <liburing/io_uring.h>
#include <linux/fuse.h>

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "fusewire/ring_slot.h"
#include "ringwork/io.h"

namespace fusewire {
namespace {

// Reads what a RingSlot keeps, and calls what the ring calls.
struct RingSlotPeer {
  static bool Waits(const RingSlot &slot) { return slot.unanswered_; }
  static bool IsRegistered(const RingSlot &slot) { return slot.registered_; }
  static uint16_t Queue(const RingSlot &slot) { return slot.queue_; }
  static uint64_t Unique(const RingSlot &slot) { return slot.header_.unique; }
  static uint32_t Opcode(const RingSlot &slot) { return slot.header_.opcode; }
  static bool IsInterrupted(const RingSlot &slot) { return slot.interrupted_; }
  static bool IsServed(const RingSlot &slot) {
    return slot.serving_.has_value();
  }
  // Where the coroutine of a request is, if it is served.
  static const void *absl_nonnull Service(const RingSlot &slot) {
    return &slot.serving_;
  }
  static bool HasPool(const RingSlot &slot) { return slot.pool_ != nullptr; }
  static uint16_t Place(const RingSlot &slot) { return slot.place_; }
  static std::span<const char> Payload(const RingSlot &slot) {
    return slot.payload_;
  }
  static std::span<const iovec, 2> Registration(const RingSlot &slot) {
    return slot.registration_;
  }
  static const fuse_uring_req_header *absl_nullable Buffers(
      const RingSlot &slot) {
    return slot.buffers_.get();
  }
  static const bedrock::FileDescriptor *absl_nonnull Device(
      const RingSlot &slot) {
    return &slot.device_;
  }
  // Gives the slot another owner. No C++ changes what a reference is of, so
  // this writes where it is, behind `registration_`. Were it elsewhere, the
  // slot would call one that the prover knows nothing of, and that fails.
  static void SetOwner(RingSlot &slot, SlotOwner *absl_nonnull owner) {
    constexpr size_t kSize = sizeof(SlotOwner *);
    bedrock::Store(
        bedrock::SpanOf(reinterpret_cast<char *>(&slot.registration_),
                        sizeof(slot.registration_) + kSize)
            .subspan(sizeof(slot.registration_)),
        owner);
  }
  static void Finished(RingSlot &slot, int result) { slot.Finished(result); }
  static void PrepareEntry(RingSlot &slot, co::RingEntry &entry) {
    slot.PrepareEntry(entry);
  }
};

}  // namespace
}  // namespace fusewire

using Peer = fusewire::RingSlotPeer;
using fusewire::RingSlot;
// What the coroutine of a server leaves: nothing until it has ended.
using ServerResult = std::optional<absl::StatusOr<size_t>>;

// The names that those files have.
extern "C" {
// This has no body. A request is in the slot and waits.
void request_waits(const RingSlot *absl_nonnull slot);
// Nor have these. The server is to be asked for the request in the slot, and
// the coroutine at `service` is to be cancelled.
void service_is_due(const RingSlot *absl_nonnull slot);
void cancel_is_due(const void *absl_nonnull service);
// These do nothing. They are checked to be called only where the request
// `unique`, which the kernel finds again by `commit`, has just come, still
// waits, or has the reply of `error` and `size`.
void HasCome(const RingSlot *absl_nonnull slot, uint64_t commit,
             uint64_t unique);
void StillWaits(const RingSlot *absl_nonnull slot, uint64_t commit,
                uint64_t unique);
void ReplyIsMade(const RingSlot *absl_nonnull slot, uint64_t commit,
                 uint64_t unique, int error, size_t size);

bool HasANewRequest(const RingSlot *absl_nullable slot, uint64_t commit,
                    uint64_t unique);
bool HasTheRequest(const RingSlot *absl_nullable slot, uint64_t commit,
                   uint64_t unique);
bool HasItsReply(const RingSlot *absl_nonnull slot, uint64_t commit,
                 uint64_t unique, int error, size_t size);
bool IsTheServersResult(const void *absl_nonnull request,
                        const ServerResult *absl_nonnull value,
                        const RingSlot *absl_nonnull claimed,
                        uint32_t server_ended, uint32_t server_ok,
                        size_t server_size);
bool IsTheServersErrno(const void *absl_nonnull status, int error,
                       int server_error);
bool LeavesTheSlot(const void *absl_nonnull request,
                   const RingSlot *absl_nonnull claimed, uint64_t of_commit,
                   uint64_t of_unique, uint32_t of_interrupt,
                   const fuse_uring_req_header *absl_nonnull at);
bool IsTheClaimed(const RingSlot *absl_nullable claimed, uint64_t of_commit,
                  uint64_t of_unique, uint32_t of_opcode, uint32_t of_interrupt,
                  uint32_t of_serving,
                  const fuse_uring_req_header *absl_nullable at,
                  int server_error);
bool WaitsForItsStart(const RingSlot *absl_nullable claimed,
                      const co::Io *absl_nullable ring,
                      const fusewire::SlotServer *absl_nullable with,
                      uint32_t of_interrupt);
bool IsServed(const void *absl_nonnull service, const co::Io *absl_nonnull io,
              const fusewire::SlotServer *absl_nonnull server,
              const RingSlot *absl_nonnull slot,
              const RingSlot *absl_nonnull claimed, uint32_t of_interrupt);
bool StaysInTheSlot(const void *absl_nonnull request,
                    const RingSlot *absl_nonnull claimed);
bool IsToBeInterrupted(const RingSlot *absl_nullable claimed,
                       uint64_t of_unique, uint32_t of_interrupt,
                       uint32_t of_serving);
bool IsPositive(int error_number);
bool IsAnError(const uintptr_t *absl_nonnull returned, int error,
               const void *absl_nullable what, size_t size);
bool IsFree(const RingSlot *absl_nullable claimed, int result);
bool IsRegisteredWith(const RingSlot *absl_nullable slot, uint64_t commit);
bool IsNotRegistered(const RingSlot *absl_nullable slot);

bool AReplyIsTakenOnceAndIsOfItsRequest(
    RingSlot *absl_nonnull claimed, uint64_t of_commit, uint64_t of_unique,
    uint32_t of_opcode, uint32_t of_interrupt, uint32_t of_serving,
    const fuse_uring_req_header *absl_nonnull at, uint32_t server_ended,
    uint32_t server_ok, size_t server_size, int server_error);
bool AStartedRequestIsServedOnce(RingSlot *absl_nonnull claimed,
                                 co::Io *absl_nonnull ring,
                                 fusewire::SlotServer *absl_nonnull with,
                                 uint32_t of_interrupt);
bool AnInterruptIsOfItsRequestAlone(RingSlot *absl_nonnull claimed,
                                    uint64_t unique, uint64_t of_unique,
                                    uint32_t of_interrupt, uint32_t of_serving);
bool AFetchedRequestWaitsInItsSlot(RingSlot *absl_nonnull claimed, int result);
bool TheNextCommandCommitsTheSlotsRequest(RingSlot *absl_nonnull slot,
                                          uint64_t commit);
bool TheFirstCommandRegistersTheSlot(RingSlot *absl_nonnull slot);
}

namespace {

bool IsAtAMultiple(const void *absl_nullable place, size_t of) {
  return std::bit_cast<uintptr_t>(place) % of == 0;
}

// Whether the two have no byte in common, and none is at the end of the memory.
bool AreApart(const void *absl_nullable a, size_t a_size,
              const void *absl_nullable b, size_t b_size) {
  auto a_at = std::bit_cast<uintptr_t>(a);
  auto b_at = std::bit_cast<uintptr_t>(b);
  return a_at <= UINTPTR_MAX - a_size && b_at <= UINTPTR_MAX - b_size &&
         (a_at + a_size <= b_at || b_at + b_size <= a_at);
}

// Whether `slot` and its buffers are two objects.
bool IsASlot(const RingSlot *absl_nullable slot) {
  if (slot == nullptr || !IsAtAMultiple(slot, alignof(RingSlot))) return false;
  const fuse_uring_req_header *buffers = Peer::Buffers(*slot);
  return buffers != nullptr &&
         IsAtAMultiple(buffers, alignof(fuse_uring_req_header)) &&
         AreApart(slot, sizeof(*slot), buffers, sizeof(*buffers));
}

const fuse_out_header &ReplyOf(const RingSlot &slot) {
  return *reinterpret_cast<const fuse_out_header *>(
      Peer::Buffers(slot)->in_out);
}

uint64_t CommitOf(const RingSlot &slot) {
  return Peer::Buffers(slot)->ring_ent_in_out.commit_id;
}

// The one that is told of a fetch. Here ends what a slot has to do with it.
class Taker final : public fusewire::SlotOwner {
 public:
  void Fetched(RingSlot &slot, const absl::Status &status) override {
    if (status.ok()) HasCome(&slot, CommitOf(slot), ReplyOf(slot).unique);
  }
};

}  // namespace

void HasCome([[maybe_unused]] const RingSlot *absl_nonnull slot,
             [[maybe_unused]] uint64_t commit,
             [[maybe_unused]] uint64_t unique) {}
void StillWaits([[maybe_unused]] const RingSlot *absl_nonnull slot,
                [[maybe_unused]] uint64_t commit,
                [[maybe_unused]] uint64_t unique) {}
void ReplyIsMade([[maybe_unused]] const RingSlot *absl_nonnull slot,
                 [[maybe_unused]] uint64_t commit,
                 [[maybe_unused]] uint64_t unique, [[maybe_unused]] int error,
                 [[maybe_unused]] size_t size) {}

// A request that waits, in the slot and in the buffers as the kernel wrote it.
// The kernel puts `unique` at the same place of both headers.
bool HasTheRequest(const RingSlot *absl_nullable slot, uint64_t commit,
                   uint64_t unique) {
  static_assert(offsetof(fuse_in_header, unique) ==
                offsetof(fuse_out_header, unique));
  return IsASlot(slot) && Peer::Waits(*slot) && Peer::IsRegistered(*slot) &&
         CommitOf(*slot) == commit && Peer::Unique(*slot) == unique &&
         ReplyOf(*slot).unique == unique;
}

// source: fs/fuse/dev_uring.c, Linux v6.18: fuse_uring_commit_fetch finds the
// request by `commit_id`, and fuse_uring_out_header_has_err asks for `unique`.
// Owed in //kernel/claims, fuse_uring_commit_fetch.c: that it ends each request
// that it finds (commit_tells_whether_its_request_has_ended).
bool HasItsReply(const RingSlot *absl_nonnull slot, uint64_t commit,
                 uint64_t unique, int error, size_t size) {
  const fuse_out_header &reply = ReplyOf(*slot);
  return !Peer::Waits(*slot) && Peer::IsRegistered(*slot) &&
         CommitOf(*slot) == commit && reply.unique == unique &&
         reply.error == error &&
         reply.len == static_cast<uint32_t>(sizeof(reply) + size) &&
         Peer::Buffers(*slot)->ring_ent_in_out.payload_sz ==
             static_cast<uint32_t>(size);
}

// One that nothing has interrupted. A read into pages of a queue with a pool
// has no buffer, as the one that it would name may be another request's.
bool HasANewRequest(const RingSlot *absl_nullable slot, uint64_t commit,
                    uint64_t unique) {
  if (!HasTheRequest(slot, commit, unique)) return false;
  bool is_in_pages = (Peer::Buffers(*slot)->ring_ent_in_out.flags &
                      FUSE_URING_ENT_ZERO_COPY) != 0;
  return !Peer::IsInterrupted(*slot) &&
         (!Peer::HasPool(*slot) || !is_in_pages ||
          Peer::Opcode(*slot) != FUSE_READ || Peer::Payload(*slot).empty());
}

// The slot as it is before TakeReply, with a request or without.
bool IsTheClaimed(const RingSlot *absl_nullable claimed, uint64_t of_commit,
                  uint64_t of_unique, uint32_t of_opcode, uint32_t of_interrupt,
                  uint32_t of_serving,
                  const fuse_uring_req_header *absl_nullable at,
                  int server_error) {
  return IsASlot(claimed) && Peer::Buffers(*claimed) == at &&
         Peer::Opcode(*claimed) == of_opcode &&
         Peer::IsInterrupted(*claimed) == (of_interrupt != 0) &&
         Peer::IsServed(*claimed) == (of_serving != 0) && server_error >= 0 &&
         (!Peer::Waits(*claimed) ||
          HasTheRequest(claimed, of_commit, of_unique));
}

// The result of the server's coroutine is in the frame of that, which is no
// part of the slot or its buffers. The claim is of each that there may be.
bool IsTheServersResult(const void *absl_nonnull /*request*/,
                        const ServerResult *absl_nonnull value,
                        const RingSlot *absl_nonnull claimed,
                        uint32_t server_ended, uint32_t server_ok,
                        size_t server_size) {
  if (value == nullptr || !IsAtAMultiple(value, alignof(ServerResult)) ||
      !AreApart(value, sizeof(*value), claimed, sizeof(*claimed)) ||
      !AreApart(value, sizeof(*value), Peer::Buffers(*claimed),
                sizeof(fuse_uring_req_header)) ||
      value->has_value() != (server_ended != 0)) {
    return false;
  }
  if (!value->has_value()) return true;
  const absl::StatusOr<size_t> &result = **value;
  return result.ok() == (server_ok != 0) &&
         (!result.ok() || *result == server_size);
}

// The end of the coroutine's frame, and of an error's text.
bool LeavesTheSlot(const void *absl_nonnull /*request*/,
                   const RingSlot *absl_nonnull claimed, uint64_t of_commit,
                   uint64_t of_unique, uint32_t of_interrupt,
                   const fuse_uring_req_header *absl_nonnull at) {
  return Peer::Buffers(*claimed) == at &&
         Peer::IsInterrupted(*claimed) == (of_interrupt != 0) &&
         HasTheRequest(claimed, of_commit, of_unique);
}

bool IsTheServersErrno(const void *absl_nonnull /*status*/, int error,
                       int server_error) {
  return error == server_error;
}

namespace {

// What fuse_out_header::error says of a server's error.
int ErrorOf(int server_error, bool is_interrupted) {
  bool is_cut_short = is_interrupted && server_error == ECANCELED;
  return -(is_cut_short ? EINTR : server_error);
}

}  // namespace

// The predicates ask for what this is given by its name.
bool AReplyIsTakenOnceAndIsOfItsRequest(
    RingSlot *absl_nonnull claimed, uint64_t of_commit, uint64_t of_unique,
    uint32_t of_opcode, uint32_t of_interrupt, uint32_t of_serving,
    [[maybe_unused]] const fuse_uring_req_header *absl_nonnull at,
    uint32_t server_ended, uint32_t server_ok, size_t server_size,
    int server_error) {
  bool waits = Peer::Waits(*claimed);
  // One of fusewire's own, which no server answers.
  bool is_no_op = of_opcode == FUSE_NOTIFY_REPLY;
  bool is_ok = is_no_op || server_ok != 0;
  if (waits) request_waits(claimed);
  bool is_taken = claimed->TakeReply();
  if (is_taken) {
    ReplyIsMade(claimed, of_commit, of_unique,
                is_ok ? 0 : ErrorOf(server_error, of_interrupt != 0),
                is_ok && !is_no_op ? server_size : 0);
  } else if (Peer::Waits(*claimed)) {
    StillWaits(claimed, of_commit, of_unique);
  }
  bool is_answered = is_no_op || (of_serving != 0 && server_ended != 0);
  return is_taken == (waits && is_answered);
}

bool WaitsForItsStart(const RingSlot *absl_nullable claimed,
                      const co::Io *absl_nullable ring,
                      const fusewire::SlotServer *absl_nullable with,
                      uint32_t of_interrupt) {
  return claimed != nullptr && IsAtAMultiple(claimed, alignof(RingSlot)) &&
         std::bit_cast<uintptr_t>(claimed) <= UINTPTR_MAX - sizeof(*claimed) &&
         Peer::Waits(*claimed) && !Peer::IsServed(*claimed) &&
         Peer::IsInterrupted(*claimed) == (of_interrupt != 0) &&
         ring != nullptr && IsAtAMultiple(ring, alignof(co::Io)) &&
         with != nullptr && IsAtAMultiple(with, alignof(fusewire::SlotServer));
}

// Owed: the server's coroutine, which these make, run and cancel, leaves what
// the slot keeps of its request alone. ring_slot.h forbids it TakeReply, Start
// and Interrupt, and nothing proves that it obeys.
bool IsServed(const void *absl_nonnull /*service*/,
              const co::Io *absl_nonnull /*io*/,
              const fusewire::SlotServer *absl_nonnull /*server*/,
              const RingSlot *absl_nonnull /*slot*/,
              const RingSlot *absl_nonnull claimed, uint32_t of_interrupt) {
  return Peer::Waits(*claimed) &&
         Peer::IsInterrupted(*claimed) == (of_interrupt != 0);
}
bool StaysInTheSlot(const void *absl_nonnull /*request*/,
                    const RingSlot *absl_nonnull claimed) {
  return Peer::Waits(*claimed);
}

bool AStartedRequestIsServedOnce(RingSlot *absl_nonnull claimed,
                                 co::Io *absl_nonnull ring,
                                 fusewire::SlotServer *absl_nonnull with,
                                 uint32_t of_interrupt) {
  // TakeReply answers fusewire's own by itself.
  if (Peer::Opcode(*claimed) != FUSE_NOTIFY_REPLY) {
    service_is_due(claimed);
    if (of_interrupt != 0) cancel_is_due(Peer::Service(*claimed));
  }
  claimed->Start(*ring, *with);
  return Peer::Waits(*claimed);
}

bool IsToBeInterrupted(const RingSlot *absl_nullable claimed,
                       uint64_t of_unique, uint32_t of_interrupt,
                       uint32_t of_serving) {
  return claimed != nullptr && IsAtAMultiple(claimed, alignof(RingSlot)) &&
         std::bit_cast<uintptr_t>(claimed) <= UINTPTR_MAX - sizeof(*claimed) &&
         Peer::Unique(*claimed) == of_unique &&
         Peer::IsInterrupted(*claimed) == (of_interrupt != 0) &&
         Peer::IsServed(*claimed) == (of_serving != 0);
}
bool AnInterruptIsOfItsRequestAlone(RingSlot *absl_nonnull claimed,
                                    uint64_t unique, uint64_t of_unique,
                                    uint32_t of_interrupt,
                                    uint32_t of_serving) {
  bool waits = Peer::Waits(*claimed);
  bool is_its = waits && unique == of_unique;
  bool is_cancelled = is_its && of_serving != 0;
  if (is_cancelled) cancel_is_due(Peer::Service(*claimed));
  claimed->Interrupt(unique);
  // What a slot keeps after the coroutine was asked to end is owed, as above.
  return Peer::Waits(*claimed) == waits &&
         (is_cancelled ||
          Peer::IsInterrupted(*claimed) == (is_its || of_interrupt != 0));
}

bool IsPositive(int error_number) { return error_number > 0; }

// source: ErrnoToStatus is for an error, and absl's status.h has OK as 1.
bool IsAnError(const uintptr_t *absl_nonnull returned, int /*error*/,
               const void *absl_nullable /*what*/, size_t /*size*/) {
  return *returned != 1;
}

// The slot while the kernel has it, and what io_uring then answers: no less
// than -4095.
bool IsFree(const RingSlot *absl_nullable claimed, int result) {
  // source: include/linux/err.h, MAX_ERRNO.
  constexpr int kLeastError = -4095;
  return IsASlot(claimed) && !Peer::Waits(*claimed) && result >= kLeastError;
}

bool AFetchedRequestWaitsInItsSlot(RingSlot *absl_nonnull claimed, int result) {
  Taker taker;
  Peer::SetOwner(*claimed, &taker);
  if (result >= 0) request_waits(claimed);
  Peer::Finished(*claimed, result);
  return true;
}

bool IsRegisteredWith(const RingSlot *absl_nullable slot, uint64_t commit) {
  return IsASlot(slot) && Peer::IsRegistered(*slot) &&
         Peer::Device(*slot) != nullptr &&
         IsAtAMultiple(Peer::Device(*slot), alignof(bedrock::FileDescriptor)) &&
         CommitOf(*slot) == commit;
}

// The slot before the kernel has ever had it.
bool IsNotRegistered(const RingSlot *absl_nullable slot) {
  return IsASlot(slot) && !Peer::IsRegistered(*slot) &&
         Peer::Device(*slot) != nullptr &&
         IsAtAMultiple(Peer::Device(*slot), alignof(bedrock::FileDescriptor));
}

namespace {

fuse_uring_cmd_req RequestOf(co::RingEntry &entry) {
  std::span<std::byte> command = entry.command();
  return bedrock::Load<fuse_uring_cmd_req>(bedrock::SpanOf(
      reinterpret_cast<const char *>(command.data()), command.size()));
}

}  // namespace

bool TheFirstCommandRegistersTheSlot(RingSlot *absl_nonnull slot) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): any may be there.
  co::RingEntry entry;
  Peer::PrepareEntry(*slot, entry);
  fuse_uring_cmd_req request = RequestOf(entry);
  std::span<const iovec, 2> parts = Peer::Registration(*slot);
  return entry.sqe.opcode == IORING_OP_URING_CMD &&
         entry.sqe.cmd_op == FUSE_IO_URING_CMD_REGISTER && request.flags == 0 &&
         request.commit_id == 0 && request.qid == Peer::Queue(*slot) &&
         request.ent_zero_copy_buf_index == Peer::Place(*slot) &&
         entry.sqe.addr == std::bit_cast<uintptr_t>(parts.data()) &&
         entry.sqe.len == parts.size() &&
         parts[0].iov_base == Peer::Buffers(*slot) &&
         parts[0].iov_len == sizeof(fuse_uring_req_header) &&
         parts[1].iov_base == Peer::Payload(*slot).data() &&
         parts[1].iov_len == Peer::Payload(*slot).size();
}

bool TheNextCommandCommitsTheSlotsRequest(RingSlot *absl_nonnull slot,
                                          uint64_t commit) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): any may be there.
  co::RingEntry entry;
  Peer::PrepareEntry(*slot, entry);
  fuse_uring_cmd_req request = RequestOf(entry);
  return entry.sqe.opcode == IORING_OP_URING_CMD &&
         entry.sqe.cmd_op == FUSE_IO_URING_CMD_COMMIT_AND_FETCH &&
         request.flags == 0 && request.commit_id == commit &&
         request.ent_zero_copy_buf_index == 0 &&
         request.qid == Peer::Queue(*slot);
}
