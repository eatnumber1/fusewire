// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/proc_dir.h"

// The SIG* names: include-cleaner looks for them in <signal.h>, not
// <csignal>.
// NOLINTNEXTLINE(modernize-deprecated-headers): the names' header.
#include <signal.h>
// WUNTRACED: include-cleaner attributes the POSIX macros to this C header.
// NOLINTNEXTLINE(modernize-deprecated-headers): the macro is defined here.
#include <stdlib.h>
#include <sys/types.h>

#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "bedrock/proc_file.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::IsEmpty;
using ::testing::Not;

// What /proc/self/mountinfo has by its path.
TEST(ProcDirTest, MyMountinfoIsTheTableOfThisProcess) {
  ASSERT_OK_AND_ASSIGN(ProcDir proc, ProcDir::Open());
  ASSERT_OK_AND_ASSIGN(std::string table, ReadMountinfo());
  ASSERT_THAT(table, Not(IsEmpty()));
  EXPECT_THAT(proc.ReadMyMountinfo(), IsOkAndHolds(table));
}

// The child is stopped, so it keeps the SIGTERM that is sent to it pending.
// A test and no proof: it is about what the kernel writes in the child's
// status. deadly_signal_test has how that is read.
TEST(ProcDirTest, AStoppedChildHasTheDeadlySignalThatItWasSent) {
  ASSERT_OK_AND_ASSIGN(ProcDir proc, ProcDir::Open());
  ASSERT_OK_AND_ASSIGN(pid_t child, syscalls::fork());
  if (child == 0) {
    LogIfFailed(syscalls::kill(syscalls::getpid(), SIGSTOP),
                "the child is not stopped");
    syscalls::_exit(0);
  }
  int status = 0;
  ASSERT_THAT(syscalls::waitpid(child, &status, WUNTRACED), IsOk());
  EXPECT_THAT(proc.HasADeadlySignal(child), IsOkAndHolds(false));
  ASSERT_THAT(syscalls::kill(child, SIGTERM), IsOk());
  EXPECT_THAT(proc.HasADeadlySignal(child), IsOkAndHolds(true));
  ASSERT_THAT(syscalls::kill(child, SIGKILL), IsOk());
  ASSERT_THAT(syscalls::waitpid(child, &status, 0), IsOk());
  EXPECT_THAT(proc.HasADeadlySignal(child),
              StatusIs(absl::StatusCode::kNotFound));
}

}  // namespace
}  // namespace dcfs
