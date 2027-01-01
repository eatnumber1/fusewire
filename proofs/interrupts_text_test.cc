// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// interrupts_text: one kernel that interrupts any request is in the module, and
// a kernel without a row is an error.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// splits a table on the heap for one given text only, which these tests do
// natively. None tried.
#include "proofs/interrupts_text.h"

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

constexpr std::string_view kAwaited =
    "interrupts fs/fuse/dev.c:a | awaited | waited for in fs/fuse/dev.c:b\n";

// The module for two releases that have `rows`.
absl::StatusOr<std::string> ModuleOf(std::string_view rows) {
  ASSIGN_OR_RETURN(
      std::vector<ReleaseTable> tables,
      SplitTables(absl::StrCat("releases 6.18\nreleases 7.4\n", rows)));
  return KernelInterruptsModule(tables);
}

auto IsRefused(std::string_view why) {
  return StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(why));
}

TEST(InterruptsTextTest, OneKernelThatInterruptsAnyRequestIsEnough) {
  EXPECT_THAT(
      ModuleOf(absl::StrCat("6.18- ", kAwaited)),
      IsOkAndHolds(HasSubstr("InterruptsAwaitedAloneEveryKernel == TRUE")));
  // Beside another function of it that asks.
  EXPECT_THAT(
      ModuleOf(absl::StrCat("6.18- ", kAwaited,
                            "7.4- interrupts fs/fuse/dev.c:c | any | waited "
                            "for in fs/fuse/dev.c:b\n")),
      IsOkAndHolds(HasSubstr("InterruptsAwaitedAloneEveryKernel == FALSE")));
}

TEST(InterruptsTextTest, AKernelWithoutARowIsAnError) {
  EXPECT_THAT(ModuleOf(absl::StrCat("6.18 ", kAwaited)),
              IsRefused("7.4 has no row"));
  EXPECT_THAT(KernelInterruptsModule({}), IsRefused("no kernel"));
}

}  // namespace
}  // namespace dcfs
