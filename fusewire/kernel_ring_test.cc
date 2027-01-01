// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/kernel_ring.h"

#include <string>
#include <string_view>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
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
using ::testing::_;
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
  // A release with the known fault, which is not warned of when refused.
  absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
  EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, _)).Times(0);
  log.StartCapturingLogs();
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

struct Release {
  std::string_view name;
  std::string_view release;
  bool has_fault;
};

class KnownFaultTest : public ::testing::TestWithParam<Release> {};

// No proof: tried static_assert, which has the range in kernel_ring.cc. The
// parsing uses absl's StrSplit and SimpleAtoi, which are not constexpr, and
// the warning is a log line of a run.
// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(KnownFaultTest, IsAcceptedAndWarnedOfOnce) {
  auto [name, release, has_fault] = GetParam();
  std::string on = TextFile("on", "Y\n");
  std::string file = TextFile("release", absl::StrCat(release, "\n"));
  absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
  EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, _)).Times(0);
  EXPECT_CALL(
      log,
      Log(absl::LogSeverity::kWarning, _,
          AllOf(HasSubstr(absl::StrCat("Linux ", release, " may have")),
                HasSubstr("the kernel may write to memory that it has freed"),
                HasSubstr("6.18.39, 7.1.4, 7.2 or later"),
                HasSubstr("unless your distribution has the fix"))))
      .Times(has_fault ? 1 : 0);
  log.StartCapturingLogs();
  EXPECT_THAT(RequireKernelRing(on, file), IsOk());
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro code
INSTANTIATE_TEST_SUITE_P(
    Releases, KnownFaultTest,
    ::testing::Values(
        Release{"NoThirdNumber", "6.18", true},
        Release{"OddThirdNumber", "6.18.x", true},
        Release{"Suffix", "6.18.12-0-virt", true},
        Release{"FixedSuffix", "6.18.68-0-virt", false},
        Release{"FixedWithAPlus", "6.18.68+", false},
        Release{"NumberAfterADash", "6.18-45-generic", true},
        Release{"Candidate", "6.19-rc1", true},
        Release{"Later", "7.3.9", false}),
    [](const ::testing::TestParamInfo<Release>& named) {
      return std::string(named.param.name);
    });

// No proof: tried static_assert, which has each edge of the numbers in
// kernel_ring.cc. Reading a string uses absl's StrSplit and SimpleAtoi, which
// are not constexpr.
TEST(SyncInitIsSafeReleaseTest, ReadsTheNumbersOfARelease) {
  for (std::string_view release :
       {"6.18.50", "6.18.50-foo", "6.18.68-0-virt", "6.18.50+", "6.18.51-rc1",
        "7.2.3-200.fc44.x86_64", "7.3-rc1", "7.3.0-rc1", "7.4.0", "8.0"}) {
    EXPECT_THAT(SyncInitIsSafeRelease(release), IsOkAndHolds(true)) << release;
  }
  for (std::string_view release :
       {"5.19.0", "6.18", "6.18.49-foo", "6.18.50-rc1", "6.19.14",
        "7.0.0-14-generic", "7.1.13", "7.2.2", "7.2.3-rc1-g0123"}) {
    EXPECT_THAT(SyncInitIsSafeRelease(release), IsOkAndHolds(false)) << release;
  }
  for (std::string_view release : {"", "7", "Linux 7.3"}) {
    EXPECT_THAT(SyncInitIsSafeRelease(release),
                StatusIs(absl::StatusCode::kInternal, HasSubstr("release")))
        << release;
  }
}

}  // namespace
}  // namespace fusewire
