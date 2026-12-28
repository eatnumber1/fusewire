// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/kernel_ring.h"

#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "bedrock/proc_file.h"
#include "bedrock/testonly/files.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::HasSubstr;

// A file that stands for the switch, with the text the kernel shows.
std::string SwitchFile(std::string_view name, std::string_view text) {
  std::string path = absl::StrCat(::testing::TempDir(), "/", name);
  EXPECT_THAT(bedrock::WriteStringToFile(path, text), IsOk());
  return path;
}

TEST(RequireKernelRingTest, AcceptsASwitchThatIsOn) {
  EXPECT_THAT(RequireKernelRing(SwitchFile("on", "Y\n")), IsOk());
}

TEST(RequireKernelRingTest, RefusesASwitchThatIsOffAndLeavesItOff) {
  std::string path = SwitchFile("off", "N\n");
  EXPECT_THAT(RequireKernelRing(path),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       AllOf(HasSubstr(absl::StrCat("write 1 to ", path)),
                             HasSubstr("fuse.enable_uring=1"))));
  EXPECT_THAT(bedrock::ReadProcFile(path), IsOkAndHolds("N\n"));
}

TEST(RequireKernelRingTest, SaysThatTheKernelHasNoSwitch) {
  std::string path = absl::StrCat(::testing::TempDir(), "/none");
  EXPECT_THAT(RequireKernelRing(path),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       AllOf(HasSubstr("no FUSE over io_uring"),
                             HasSubstr("Linux 6.14 or later"),
                             HasSubstr("CONFIG_FUSE_IO_URING"))));
}

}  // namespace
}  // namespace fusewire
