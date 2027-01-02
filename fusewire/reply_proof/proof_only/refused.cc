// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What refused.txt proves of Refuse: that the request is answered, once, or the
// connection is told to end. A claim has one request, and its right to an
// answer is of the address of its device.
//
// Which requests wait is asked of the product's own AwaitsReply, so an opcode
// that it has wrong is not found here. It is held to the kernels' rows by
// //fusewire:decoder_check_test, ARequestAwaitsAReplyWhenItsRowSaysSo.
#include <bits/types/struct_iovec.h>
#include <linux/fuse.h>

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>

#include "absl/base/nullability.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "bedrock/fd.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/refusal.h"

// The names that refused.txt has.
extern "C" {
// These have no body. A request comes that waits for an answer.
void request_comes(const bedrock::FileDescriptor *absl_nonnull device);
// The end of the connection ends each request.
void connection_ends(const bedrock::FileDescriptor *absl_nonnull device);
// The status that says ENOENT.
// NOLINTNEXTLINE(readability-identifier-naming): a variable of the claims.
extern const uintptr_t status_of_enoent;

bool MayStillWait(const uintptr_t *absl_nonnull returned,
                  const void *absl_nonnull given,
                  const struct iovec *absl_nonnull parts, size_t count,
                  uint64_t awaited);
bool SaysEnoent(const uintptr_t *absl_nonnull status, int error);
bool AreThere(const bedrock::FileDescriptor *absl_nullable device,
              const absl::Status *absl_nullable reason, uint64_t awaited);
bool ReturnsItsLog(const void *absl_nonnull log, const void *absl_nonnull what,
                   const void *absl_nullable returned);
bool ARefusedRequestIsAnsweredOrTheConnectionEnds(
    const bedrock::FileDescriptor *absl_nonnull device,
    const absl::Status *absl_nonnull reason, uint32_t opcode, uint64_t awaited);
}

namespace {

bool IsOfARequest(uint64_t unique) {
  constexpr uint64_t kOfAnInterrupt = 1;  // fs/fuse: FUSE_INT_REQ_BIT
  return unique != 0 && (unique & kOfAnInterrupt) == 0;
}

}  // namespace

// After a write of `parts` to the device, which returned `returned`.
// `awaited` is that of the claim, by its name: Refuse has nothing named so.
// Owed in //kernel/claims, fuse_dev_do_write.c: that the kernel has ended the
// request where it took such a reply (taken_answer_has_ended_its_request), and
// where it says ENOENT (answer_to_none_has_ended_it_or_finds_none).
bool MayStillWait(const uintptr_t *absl_nonnull returned,
                  const void *absl_nonnull /*given*/,
                  const struct iovec *absl_nonnull parts, size_t count,
                  uint64_t awaited) {
  // source: absl's status.h, where OK is the number 1.
  bool is_ok = *returned == 1;
  if (!is_ok && *returned != status_of_enoent) return true;
  const auto *header = static_cast<const fuse_out_header *>(parts->iov_base);
  return !IsOfARequest(awaited) || count != 1 ||
         parts->iov_len != sizeof(*header) || header->unique != awaited ||
         header->len != sizeof(*header) || header->error != -EIO;
}

// The id too is the kernel's: fuse_get_unique_locked counts up by 2 from 0.
// A write for 0 is a notification, and one for an odd id an interrupt's reply:
// both succeed and end no request (fuse_dev_do_write, Linux v6.18).
bool AreThere(const bedrock::FileDescriptor *absl_nullable device,
              const absl::Status *absl_nullable reason, uint64_t awaited) {
  auto is_at_a_multiple = [](const void *absl_nullable place, size_t of) {
    return std::bit_cast<uintptr_t>(place) % of == 0;
  };
  return device != nullptr && reason != nullptr && IsOfARequest(awaited) &&
         is_at_a_multiple(device, alignof(bedrock::FileDescriptor)) &&
         is_at_a_multiple(reason, alignof(absl::Status));
}

bool ReturnsItsLog(const void *absl_nonnull log,
                   const void *absl_nonnull /*what*/,
                   const void *absl_nullable returned) {
  return returned == log;
}

bool SaysEnoent(const uintptr_t *absl_nonnull status, int error) {
  return (error == ENOENT) == (*status == status_of_enoent);
}

bool ARefusedRequestIsAnsweredOrTheConnectionEnds(
    const bedrock::FileDescriptor *absl_nonnull device,
    const absl::Status *absl_nonnull reason, uint32_t opcode,
    uint64_t awaited) {
  if (dcfs::AwaitsReply(opcode)) request_comes(device);
  fusewire::Refuse(*device, {.opcode = opcode, .unique = awaited}, *reason,
                   [device](const absl::Status &) { connection_ends(device); });
  return true;
}
