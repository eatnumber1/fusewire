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

// A file that stands for one of the kernel's, with the text that it shows.
std::string TextFile(std::string_view name, std::string_view text) {
  std::string path = absl::StrCat(::testing::TempDir(), "/", name);
  EXPECT_THAT(bedrock::WriteStringToFile(path, text), IsOk());
  return path;
}

// The release of a kernel that fusewire supports.
std::string Supported() { return TextFile("supported", "6.18.0\n"); }

TEST(RequireKernelRingTest, AcceptsASwitchThatIsOn) {
  EXPECT_THAT(RequireKernelRing(TextFile("on", "Y\n"), Supported()), IsOk());
}

// No proof: the release is read from a file, by a system call. None tried.
TEST(RequireKernelRingTest, TakesLinux618AndLater) {
  std::string on = TextFile("on", "Y\n");
  for (std::string_view release :
       {"6.18.0", "6.18.68-0-virt", "6.19-rc1", "7.0.1", "10.0.0"}) {
    EXPECT_THAT(
        RequireKernelRing(on, TextFile("release", absl::StrCat(release, "\n"))),
        IsOk())
        << release;
  }
  for (std::string_view release : {"6.17.13", "6.14.0-37-generic", "5.19.0"}) {
    EXPECT_THAT(
        RequireKernelRing(on, TextFile("release", absl::StrCat(release, "\n"))),
        StatusIs(absl::StatusCode::kFailedPrecondition,
                 AllOf(HasSubstr(absl::StrCat("Linux ", release)),
                       HasSubstr("Linux 6.18 or later"))));
  }
  for (std::string_view release : {"", "6", "6.x", "Linux 6.18"}) {
    EXPECT_THAT(RequireKernelRing(on, TextFile("release", release)),
                StatusIs(absl::StatusCode::kInternal, HasSubstr("release")))
        << release;
  }
  EXPECT_THAT(
      RequireKernelRing(on, absl::StrCat(::testing::TempDir(), "/no_release")),
      StatusIs(absl::StatusCode::kNotFound));
}

TEST(RequireKernelRingTest, RefusesASwitchThatIsOffAndLeavesItOff) {
  std::string path = TextFile("off", "N\n");
  EXPECT_THAT(RequireKernelRing(path, Supported()),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       AllOf(HasSubstr(absl::StrCat("write 1 to ", path)),
                             HasSubstr("fuse.enable_uring=1"))));
  EXPECT_THAT(bedrock::ReadProcFile(path), IsOkAndHolds("N\n"));
}

TEST(RequireKernelRingTest, SaysThatTheKernelHasNoSwitch) {
  std::string path = absl::StrCat(::testing::TempDir(), "/none");
  EXPECT_THAT(RequireKernelRing(path, Supported()),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       AllOf(HasSubstr("no FUSE over io_uring"),
                             HasSubstr("Linux 6.18 or later"),
                             HasSubstr("CONFIG_FUSE_IO_URING"))));
}

}  // namespace
}  // namespace fusewire
