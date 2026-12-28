// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/proc_dir.h"

#include <string>

#include "absl/status/status_matchers.h"
#include "bedrock/proc_file.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::testing::IsEmpty;
using ::testing::Not;

// What /proc/self/mountinfo has by its path.
TEST(ProcDirTest, MyMountinfoIsTheTableOfThisProcess) {
  ASSERT_OK_AND_ASSIGN(ProcDir proc, ProcDir::Open());
  ASSERT_OK_AND_ASSIGN(std::string table, ReadMountinfo());
  ASSERT_THAT(table, Not(IsEmpty()));
  EXPECT_THAT(proc.ReadMyMountinfo(), IsOkAndHolds(table));
}

}  // namespace
}  // namespace dcfs
