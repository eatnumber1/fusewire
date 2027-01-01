// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What id_decoded.txt and id_moved.txt prove of a message's id, `unique`: that
// the decoder gives it as it is, and that a move of what it gives keeps it.
// init_answered.txt takes both for granted.
#include <linux/fuse.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "fusewire/fuse_wire.h"

// The names that those files have.
extern "C" {
bool IsAMessage(std::span<const char> message, uint64_t unique);
bool IsARequest(const dcfs::DecodedRequest *absl_nullable from,
                uint64_t unique);
bool LeavesTheHeader(const void *absl_nonnull to,
                     const void *absl_nonnull other,
                     const dcfs::DecodedRequest *absl_nonnull moved,
                     uint64_t unique);
bool IsStillTheOne(const dcfs::DecodedRequest *absl_nonnull moved,
                   const dcfs::DecodedRequest *absl_nonnull other);
bool IsAnErrorOfAMessage(const uintptr_t *absl_nonnull returned, int value,
                         const char *absl_nullable what, size_t size);
bool TheDecoderGivesTheIdAsItIs(std::span<const char> message,
                                dcfs::SessionState state, uint64_t unique);
bool AMoveKeepsTheId(dcfs::DecodedRequest *absl_nonnull from, uint64_t unique);
}

// The id is asked for only of a message that has a header; the decoder has to
// refuse a shorter one by itself.
bool IsAMessage(std::span<const char> message, uint64_t unique) {
  // No object is larger.
  if (message.data() == nullptr || message.size() > PTRDIFF_MAX) return false;
  if (message.size() < sizeof(fuse_in_header)) return true;
  const auto *header = static_cast<const fuse_in_header *>(
      static_cast<const void *>(message.data()));
  return header->unique == unique;
}

bool TheDecoderGivesTheIdAsItIs(std::span<const char> message,
                                dcfs::SessionState state, uint64_t unique) {
  absl::StatusOr<dcfs::DecodedRequest> decoded =
      dcfs::DecodeDeviceMessage(message, state);
  return !decoded.ok() || (message.size() >= sizeof(fuse_in_header) &&
                           decoded->header.unique == unique);
}

bool IsARequest(const dcfs::DecodedRequest *absl_nullable from,
                uint64_t unique) {
  return from != nullptr &&
         std::bit_cast<uintptr_t>(from) % alignof(dcfs::DecodedRequest) == 0 &&
         from->header.unique == unique;
}

// `to` is the body of the claim's `moved`, whose header is there already.
bool LeavesTheHeader(const void *absl_nonnull /*to*/,
                     const void *absl_nonnull /*other*/,
                     const dcfs::DecodedRequest *absl_nonnull moved,
                     uint64_t unique) {
  return moved->header.unique == unique;
}

// As AMoveKeepsTheId proves. The move leaves the header that it reads.
bool IsStillTheOne(const dcfs::DecodedRequest *absl_nonnull moved,
                   const dcfs::DecodedRequest *absl_nonnull other) {
  return moved->header.unique == other->header.unique;
}

// source: absl's status.h, where OK is the number 1.
bool IsAnErrorOfAMessage(const uintptr_t *absl_nonnull returned, int /*value*/,
                         const char *absl_nullable /*what*/, size_t /*size*/) {
  return *returned != 1;
}

bool AMoveKeepsTheId(dcfs::DecodedRequest *absl_nonnull from, uint64_t unique) {
  dcfs::DecodedRequest moved(std::move(*from));
  return moved.header.unique == unique;
}
