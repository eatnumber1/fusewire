// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// fusewire/testonly/test_environment.h: a variable of the environment.
#include "fusewire/testonly/test_environment.h"

#include <string>

#include "gtest/gtest-spi.h"
#include "gtest/gtest.h"

namespace {

using dcfs::RequiredVariable;

TEST(TestEnvironmentTest, TheProcessEnvironmentHasTestTmpdir) {
  EXPECT_NE(RequiredVariable("TEST_TMPDIR"), "");
}

TEST(TestEnvironmentTest, ARequiredVariableThatIsNotSetFailsTheTest) {
  std::string value = "x";
  EXPECT_NONFATAL_FAILURE(value = RequiredVariable("DCFS_NO_SUCH_VARIABLE"),
                          "is not set");
  EXPECT_EQ(value, "");
}

}  // namespace
