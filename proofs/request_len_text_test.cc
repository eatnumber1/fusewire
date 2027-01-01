// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// request_len_text: what one kernel counts is in the header, and a row it
// cannot read is an error.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// puts numbers into sets on the heap for one given text only, which these tests
// do natively. None tried.
#include "proofs/request_len_text.h"

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::HasSubstr;

constexpr std::string_view kLen =
    "fs/fuse/dev.c:fuse_send_one header len is 40 and the size of each "
    "argument\n";

// The header for two releases that have `rows`.
absl::StatusOr<std::string> HeaderOf(std::string_view rows) {
  ASSIGN_OR_RETURN(
      std::vector<ReleaseTable> tables,
      SplitTables(absl::StrCat("releases 6.18\nreleases 7.4\n", rows)));
  return RequestLenHeader(tables);
}

auto IsRefused(std::string_view why) {
  return StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(why));
}

TEST(RequestLenTextTest, EachNumberThatAKernelHasIsInTheHeader) {
  EXPECT_THAT(
      HeaderOf(absl::StrCat("6.18- ", kLen,
                            "6.18- a.c:b header opcode as `args->opcode`\n")),
      IsOkAndHolds(HasSubstr("<uint32_t>({40});")));
  EXPECT_THAT(
      HeaderOf(absl::StrCat(
          "6.18- ", kLen,
          "7.4- a.c:b header len is 48 and the size of each argument\n")),
      IsOkAndHolds(HasSubstr("<uint32_t>({40, 48});")));
}

TEST(RequestLenTextTest, ALenThatIsSaidInAnotherWayIsAnError) {
  for (std::string_view rest :
       {"as `size`", "is 40", "is N and the size of each argument",
        "was 40 and the size of each argument"}) {
    EXPECT_THAT(HeaderOf(absl::StrCat("6.18- ", kLen, "7.4- a.c:b header len ",
                                      rest, "\n")),
                IsRefused("cannot read"))
        << rest;
  }
}

TEST(RequestLenTextTest, AKernelWithoutARowIsAnError) {
  EXPECT_THAT(HeaderOf(absl::StrCat("6.18 ", kLen)),
              IsRefused("7.4 has no row"));
  EXPECT_THAT(RequestLenHeader({}), IsRefused("no kernel"));
}

}  // namespace
}  // namespace dcfs
