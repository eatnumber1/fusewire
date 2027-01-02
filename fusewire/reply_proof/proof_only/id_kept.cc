// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What id_decoded.txt and id_moved.txt prove of a message's id, `unique`: that
// the decoder gives it as it is, and that a move of what it gives keeps it.
// init_answered.txt takes both for granted. The decoder gives the rest of the
// header as it is too.
#include <linux/fuse.h>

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
// This has no body: any request may be at `place` then.
void a_request_is_put(dcfs::DecodedRequest *absl_nonnull place);
bool IsAnErrorOfAMessage(const uintptr_t *absl_nonnull returned, int value,
                         const void *absl_nullable what, size_t size);
bool StaysAnErrorToo(uintptr_t given, const void *absl_nullable location,
                     uintptr_t returned);
bool TheDecoderGivesTheIdAsItIs(std::span<const char> message,
                                dcfs::SessionState state, uint64_t unique);
bool AMoveKeepsTheId();
}

// The files say so of what a move or the end of a body changes: these bytes,
// and so not the header beside it.
constexpr size_t kBytesOfABody = 120;  // source: id_moved.txt
static_assert(sizeof(dcfs::RequestBody) == kBytesOfABody);

// The id is asked for only of a message that has a header; the decoder has to
// refuse a shorter one by itself.
bool IsAMessage(std::span<const char> message, uint64_t unique) {
  // No object is larger.
  if (message.data() == nullptr || message.size() > PTRDIFF_MAX) return false;
  if (message.size() < sizeof(fuse_in_header)) return true;
  const void *place = message.data();
  const auto *header = static_cast<const fuse_in_header *>(place);
  return header->unique == unique;
}

bool TheDecoderGivesTheIdAsItIs(std::span<const char> message,
                                dcfs::SessionState state, uint64_t unique) {
  absl::StatusOr<dcfs::DecodedRequest> decoded =
      dcfs::DecodeDeviceMessage(message, state);
  if (message.size() < sizeof(fuse_in_header)) return !decoded.ok();
  const void *place = message.data();
  const auto *in = static_cast<const fuse_in_header *>(place);
  auto is_as_it_is = [in, unique](const dcfs::RequestHeader &out) {
    return out.unique == unique && out.opcode == in->opcode &&
           out.nodeid == in->nodeid && out.uid == in->uid &&
           out.gid == in->gid && out.pid == in->pid;
  };
  return !decoded.ok() || is_as_it_is(decoded->header);
}

// source: absl's status.h, where OK is the number 1.
bool IsAnErrorOfAMessage(const uintptr_t *absl_nonnull returned, int /*value*/,
                         const void *absl_nullable /*what*/, size_t /*size*/) {
  return *returned != 1;
}

bool StaysAnErrorToo(uintptr_t given, const void *absl_nullable /*location*/,
                     uintptr_t returned) {
  return given == 1 || returned != 1;
}

bool AMoveKeepsTheId() {
  // It has the place, and begins and ends nothing there.
  union Place {
    Place() {}
    Place(const Place &) = delete;
    Place &operator=(const Place &) = delete;
    Place(Place &&) = delete;
    Place &operator=(Place &&) = delete;
    ~Place() {}
    dcfs::DecodedRequest request;
  } from;
  a_request_is_put(&from.request);
  uint64_t unique = from.request.header.unique;
  dcfs::DecodedRequest moved(std::move(from.request));
  return moved.header.unique == unique;
}
