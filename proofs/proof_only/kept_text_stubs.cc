// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// StrCat of four parts, for a proof of what a refusal says. The decoder's last
// part is what is wrong. The stubs of every proof drop the text
// (@bedrock//bedrock/proof:stubs); this one keeps the last part, and gives the
// same empty string. The decoder passes a literal there for the refusals that
// fusewire/proof/header_refusal_test.cc looks at, so the part is still there to
// be read.
#include <string>
#include <string_view>

#include "absl/algorithm/container.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "fusewire/fuse_wire.h"

namespace dcfs {
namespace {
using Part = absl::AlphaNum;
std::string_view kept;
}  // namespace

// The linker resolves these names: the first is the symbol it overrides, whose
// type it has, and the test declares the second.
// NOLINTBEGIN(misc-use-internal-linkage,modernize-use-string-view)
std::string
StrCatFour(const Part &, const Part &, const Part &, const Part &last) __asm__(
    "_ZN4absl12lts_202608176StrCatERKNS0_8AlphaNumES3_S3_S3_");
bool Says(const absl::StatusOr<DecodedRequest> &refused, std::string_view what);

std::string StrCatFour(const Part &, const Part &, const Part &,
                       const Part &last) {
  kept = last.Piece();
  return {};
}

bool Says(const absl::StatusOr<DecodedRequest> &, std::string_view what) {
  // Byte by byte: crux-llvm has no memcmp, which == would call.
  return absl::c_equal(kept, what, [](char a, char b) { return a == b; });
}
// NOLINTEND(misc-use-internal-linkage,modernize-use-string-view)

}  // namespace dcfs
