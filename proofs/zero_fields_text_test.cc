// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// zero_fields_text: a field is in the header only if each kernel says that it
// is 0, and a kernel that says nothing of any field is an error.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// splits a table on the heap for one given text only, which these tests do
// natively. None tried.
#include "proofs/zero_fields_text.h"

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
using ::testing::AllOf;
using ::testing::HasSubstr;
using ::testing::Not;

// The header for two releases that have `rows`.
absl::StatusOr<std::string> HeaderOf(std::string_view rows) {
  ASSIGN_OR_RETURN(
      std::vector<ReleaseTable> tables,
      SplitTables(absl::StrCat("releases 6.18\nreleases 7.4\n", rows)));
  return ZeroFieldsHeader(tables);
}

auto IsRefused(std::string_view why) {
  return StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(why));
}

TEST(ZeroFieldsTextTest, AFieldIsZeroOnlyIfEachKernelSaysSo) {
  EXPECT_THAT(
      HeaderOf("6.18- field fuse_a_in.both is 0\n"
               "6.18- field fuse_a_in.inner.both is 0\n"
               "6.18 field fuse_a_in.once is 0\n"
               "6.18- field fuse_a_in.said_twice is 0\n"
               "7.4- field fuse_a_in.said_twice is 0 or stored | by=f.c:g\n"
               "6.18 field fuse_a_in.stored is 0\n"
               "7.4- field fuse_a_in.stored is 0 or stored | by=f.c:g\n"),
      IsOkAndHolds(
          AllOf(HasSubstr("kIsZeroInEveryKernel<&fuse_a_in::both> = true;"),
                Not(HasSubstr("inner")), Not(HasSubstr("once")),
                Not(HasSubstr("said_twice")), Not(HasSubstr("stored")))));
}

TEST(ZeroFieldsTextTest, AKernelWithoutARowIsAnError) {
  EXPECT_THAT(HeaderOf("6.18 field fuse_a_in.b is 0\n7.4- other row\n"),
              IsRefused("7.4 has no row of a field"));
  EXPECT_THAT(ZeroFieldsHeader({}), IsRefused("no kernel"));
}

}  // namespace
}  // namespace dcfs
