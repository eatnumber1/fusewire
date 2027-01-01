// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the crux-llvm harnesses share.
// Every harness of the decoder: a message of any length and any bytes, the
// header's opcode assumed and nothing else of it. No induction is needed for
// that: neither the decoder nor the expectation has a loop over a name or data
// (each is a view into the message, whose end memchr or a count of the request
// says), so a run follows the same few paths whatever the length is. The
// decoder's verdict and decoded request are checked against the harness's
// expectation, which includes the header's `len`, `total_extlen` and the
// session's state.
#ifndef PROOFS_HARNESS_COMMON_H_
#define PROOFS_HARNESS_COMMON_H_

#include <linux/fuse.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <source_location>
#include <span>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "bedrock/proof/crucible.h"
#include "bedrock/span_of.h"
#include "fusewire/decoder_reference.h"
#include "fusewire/fuse_wire.h"
#include "proofs/expectations.h"
#include "proofs/flag_words.h"
#include "proofs/zero_fields.h"

namespace dcfs {

// A condition the proof assumes.
inline void Assume(bool condition, std::source_location where =
                                       std::source_location::current()) {
  CrucibleAssume(static_cast<uint8_t>(condition), where.file_name(),
                 static_cast<int>(where.line()));
}

// A condition the proof checks; the tool names `what` (a part of the decoded
// request, or "verdict": a literal, which is a C string) when it disproves it,
// which a canary expects.
inline void Check(bool condition, std::string_view what) {
  CrucibleAssert(static_cast<uint8_t>(condition), what.data(), 0);
}

// A failed check is a disproof: the `check` the expectations take.
struct Disproof {
  void operator()(bool condition, std::string_view what) const {
    Check(condition, what);
  }
  // No request holds `fields`, as each kernel leaves them 0.
  template <auto... fields>
  void EachIsZero(LeftOutAsZero<fields...>) const {
    Check((kIsZeroInEveryKernel<fields> && ...), "left-out");
  }
  // No kernel sets a bit of `field` but those of `given` and `dropped`, and a
  // kernel sets each of `dropped`.
  template <auto field>
  void HasTheBits(uint64_t given, uint64_t dropped) const {
    Check((kBitsOfAnyKernel<field> & ~(given | dropped)) == 0, "unknown-bits");
    Check((dropped & ~kBitsOfAnyKernel<field>) == 0, "stale-bits");
  }
  // `body` of one index below `count`, which is any of them: what is proved of
  // it is proved of each, without a loop that would have to end.
  template <typename Body>
  void ForEach(size_t count, Body body) const {
    if (count == 0) return;
    auto i = static_cast<size_t>(CrucibleInt64("i"));
    Assume(i < count);
    body(i);
  }
};

// Any size that memory can have: no object is larger (PTRDIFF_MAX), and no
// proof takes a smaller bound for what it proves of every size.
inline size_t AnySize(std::string_view what) {
  auto size = static_cast<size_t>(CrucibleInt64(what.data()));
  Assume(std::in_range<ptrdiff_t>(size));
  return size;
}

// `size` bytes, each of any value, in an allocation of exactly that size: the
// tool finds a read before their start or past their end. The size may be a
// symbol, so one run is of every size.
class AnyBytes {
 public:
  explicit AnyBytes(size_t size)
      : bytes_(SpanOf(static_cast<char *absl_nonnull>(::operator new(size)),
                      size)) {
    CrucibleHavocMemory(bytes_.data(), bytes_.size());
  }
  // Never freed: a run is one main(), and the tool does not look for leaks.

  std::span<const char> bytes() const { return bytes_; }
  std::span<char> writable() { return bytes_; }

 private:
  std::span<char> bytes_;
};

// The opcode of the message's header, assumed; the rest of it is the
// expectation's (ExpectedByHeader).
inline void AssumeOpcode(std::span<const char> message, uint32_t opcode) {
  if (message.size() >= kHeader) {
    Assume(Load<fuse_in_header>(message).opcode == opcode);
  }
}

inline SessionState StateOf(bool initialized) {
  return initialized ? SessionState::kInitialized : SessionState::kAwaitingInit;
}

// Whether the header lets the message through: it is whole, `len` is its
// size, there is no extension, and the state is one that takes the opcode
// (only INIT before INIT, and no INIT after).
inline bool ExpectedByHeader(std::span<const char> message, uint32_t opcode,
                             bool initialized) {
  if (message.size() < kHeader) return false;
  auto header = Load<fuse_in_header>(message);
  return header.len == message.size() && header.total_extlen == 0 &&
         ((opcode == FUSE_INIT) != initialized);
}

// The decoded header against the message's: every field of it.
inline void CheckHeader(const RequestHeader &decoded,
                        std::span<const char> message) {
  CheckHeaderWith(Disproof{}, decoded, message);
}

inline absl::StatusOr<DecodedRequest> Decode(std::span<const char> message,
                                             SessionState state) {
  return DecodeDeviceMessage(message, state);
}

}  // namespace dcfs

#endif  // PROOFS_HARNESS_COMMON_H_
