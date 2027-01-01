// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What init_answered.txt proves of AnswerInit: that the INIT is answered, once,
// or an error says that it is not, so that the caller ends the connection. The
// right to the answer is of the address of the device, as in refused.cc.
#include <bits/types/struct_iovec.h>
#include <linux/fuse.h>

#include <bit>
#include <cstddef>
#include <cstdint>

#include "absl/base/nullability.h"
#include "absl/status/status_builder.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_answer.h"
#include "fusewire/init_choice.h"

// What the file system chooses, or an error. It has no body.
absl::StatusOr<dcfs::InitChoice> Chosen(const dcfs::InitOffer &offer);

// The parts of the one write.
struct ReplyParts {
  struct iovec header;
  struct iovec body;
};

// The names that init_answered.txt has.
extern "C" {
// These have no body. The INIT waits from the mount on, with the id `unique`.
void init_waits(const bedrock::FileDescriptor *absl_nonnull device,
                uint64_t unique);
// The end of the connection ends each request.
void connection_ends(const bedrock::FileDescriptor *absl_nonnull device);

bool IsNotAnswered(const uintptr_t *absl_nonnull returned,
                   const void *absl_nonnull given,
                   const ReplyParts *absl_nonnull parts, size_t count,
                   uint64_t awaited);
bool FitsTheBuffer(const absl::StatusOr<size_t> *absl_nonnull returned,
                   const void *absl_nonnull device,
                   const void *absl_nonnull buffer);
bool IsTheOneThatWaits(
    const absl::StatusOr<dcfs::DecodedRequest> *absl_nonnull returned,
    const char *absl_nullable message, size_t size, int state,
    uint64_t awaited);
bool IsStillTheOne(const dcfs::DecodedRequest *absl_nonnull moved,
                   const dcfs::DecodedRequest *absl_nonnull from,
                   uint64_t awaited);
bool IsAnError(const uintptr_t *absl_nonnull returned,
               const void *absl_nonnull builder);
bool StaysAnError(uintptr_t given, const void *absl_nullable location,
                  uintptr_t returned);
bool ReturnsItself(const void *absl_nonnull builder,
                   const void *absl_nonnull what,
                   const void *absl_nullable returned);
bool IsADevice(const bedrock::FileDescriptor *absl_nullable device);
bool AnInitIsAnsweredOrTheConnectionEnds(
    const bedrock::FileDescriptor *absl_nonnull device, uint64_t awaited);
}

namespace {

bool IsAtAMultiple(const void *absl_nullable place, size_t of) {
  return std::bit_cast<uintptr_t>(place) % of == 0;
}

}  // namespace

// After a write of `parts` to the device, which returned `returned`. After an
// error the caller ends the connection, also if the INIT has ended already.
// `awaited` is that of the claim, by its name.
bool IsNotAnswered(const uintptr_t *absl_nonnull returned,
                   const void *absl_nonnull /*given*/,
                   const ReplyParts *absl_nonnull parts, size_t count,
                   uint64_t awaited) {
  // source: absl's status.h, where OK is the number 1.
  if (*returned != 1) return true;
  const auto *header =
      static_cast<const fuse_out_header *>(parts->header.iov_base);
  const auto *body = static_cast<const fuse_init_out *>(parts->body.iov_base);
  return count != 2 || parts->header.iov_len != sizeof(*header) ||
         parts->body.iov_len != sizeof(fuse_init_out) ||
         header->unique != awaited || header->error != 0 ||
         header->len != sizeof(*header) + sizeof(fuse_init_out) ||
         body->major != FUSE_KERNEL_VERSION;
}

// fs/fuse/dev.c:fuse_dev_do_read gives no more than it is asked for.
bool FitsTheBuffer(const absl::StatusOr<size_t> *absl_nonnull returned,
                   const void *absl_nonnull /*device*/,
                   const void *absl_nonnull /*buffer*/) {
  return !returned->ok() || **returned <= FUSE_MIN_READ_BUFFER;
}

// What is decoded before the INIT is answered is an INIT, or it is refused. A
// connection has one (fs/fuse/inode.c:fuse_send_init, Linux v6.18), and the
// decoder gives its id as it is.
bool IsTheOneThatWaits(
    const absl::StatusOr<dcfs::DecodedRequest> *absl_nonnull returned,
    const char *absl_nullable /*message*/, size_t /*size*/, int /*state*/,
    uint64_t awaited) {
  return !returned->ok() || (*returned)->header.unique == awaited;
}

// A move of what was decoded.
bool IsStillTheOne(const dcfs::DecodedRequest *absl_nonnull moved,
                   const dcfs::DecodedRequest *absl_nonnull /*from*/,
                   uint64_t awaited) {
  return moved->header.unique == awaited;
}

// Of a StatusBuilder. AnswerInit makes each of an error.
bool IsAnError(const uintptr_t *absl_nonnull returned,
               const void *absl_nonnull /*builder*/) {
  return *returned != 1;
}

// absl::Status calls it of an error alone, which it gives a place.
bool StaysAnError(uintptr_t /*given*/, const void *absl_nullable /*location*/,
                  uintptr_t returned) {
  return returned != 1;
}

bool ReturnsItself(const void *absl_nonnull builder,
                   const void *absl_nonnull /*what*/,
                   const void *absl_nullable returned) {
  return returned == builder &&
         IsAtAMultiple(returned, alignof(absl::StatusBuilder));
}

bool IsADevice(const bedrock::FileDescriptor *absl_nullable device) {
  return device != nullptr &&
         IsAtAMultiple(device, alignof(bedrock::FileDescriptor));
}

bool AnInitIsAnsweredOrTheConnectionEnds(
    const bedrock::FileDescriptor *absl_nonnull device, uint64_t awaited) {
  init_waits(device, awaited);
  absl::StatusOr<fusewire::PayloadSize> payload = fusewire::AnswerInit(
      *device, [](const dcfs::InitOffer &offer) { return Chosen(offer); });
  if (!payload.ok()) connection_ends(device);
  return true;
}
