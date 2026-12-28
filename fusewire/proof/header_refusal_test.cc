// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The text of a refusal of a request's header, for every header: the refusals
// are all EIO, so only the text says what is wrong. That they are refusals, and
// that nothing else of the header is refused, is proved in //proofs.
#include <linux/fuse.h>

#include <array>
#include <bit>
#include <cstdint>
#include <string_view>

#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "bedrock/proof/proved_test.h"
#include "fusewire/fuse_wire.h"
#include "gtest/gtest.h"

namespace dcfs {

// Whether `refused` says `what` is wrong. The proof's build replaces the code
// that joins the text, and keeps `what` of it
// (proofs/proof_only/kept_text_stubs.cc).
#ifdef BEDROCK_PROOF
bool Says(const absl::StatusOr<DecodedRequest> &refused, std::string_view what);
#else
namespace {
bool Says(const absl::StatusOr<DecodedRequest> &refused,
          std::string_view what) {
  return absl::StrContains(refused.status().ToString(), what);
}
}  // namespace
#endif

namespace {

constexpr std::string_view kExtension = "an extension, which dcfs never grants";
constexpr std::string_view kSecondInit = "a second INIT";
constexpr std::string_view kBeforeInit = "a request before INIT";

PROVED_TEST(HeaderRefusalProof, SaysWhatIsWrong) {
  fuse_in_header header = {};
  header.len = sizeof(header);
  header.opcode = Either("init") ? FUSE_INIT : Any32("opcode");
  header.total_extlen =
      Either("extended") ? static_cast<uint16_t>(Any32("total_extlen")) : 0;
  bool initialized = Either("initialized");
  bool is_init = header.opcode == FUSE_INIT;
  bool extended = header.total_extlen != 0;
  bool second = !extended && is_init && initialized;
  bool early = !extended && !is_init && !initialized;
  SOMETIMES(extended);
  SOMETIMES(second);
  SOMETIMES(early);
  if (!extended && !second && !early) return;

  auto message = std::bit_cast<std::array<char, sizeof(header)>>(header);
  auto decoded =
      DecodeDeviceMessage(message, initialized ? SessionState::kInitialized
                                               : SessionState::kAwaitingInit);
  if (extended) {
    EXPECT_TRUE(Says(decoded, kExtension));
  } else if (second) {
    EXPECT_TRUE(Says(decoded, kSecondInit));
  } else {
    EXPECT_TRUE(Says(decoded, kBeforeInit));
  }
}

}  // namespace
}  // namespace dcfs
