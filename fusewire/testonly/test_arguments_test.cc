// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// fusewire/testonly/test_arguments.h: command-line arguments of a test.
// No proof: none tried; RequiredArgument reports missing arguments with
// googletest's ADD_FAILURE macro and stores values in a process-wide
// absl::flat_hash_map, which bedrock's prover does not model.
#include "fusewire/testonly/test_arguments.h"

#include <string>
#include <string_view>
#include <vector>

#include "gtest/gtest-spi.h"
#include "gtest/gtest.h"

namespace {

using dcfs::RequiredArgument;
using dcfs::SetTestArguments;

TEST(TestArgumentsTest, ReturnsTheValueOfAFlagWithEquals) {
  std::vector<std::string_view> args = {"--TABLE=a=b"};
  SetTestArguments(args);
  EXPECT_EQ(RequiredArgument("TABLE"), "a=b");
}

TEST(TestArgumentsTest, FailsWhenAnArgumentIsMissingOrMalformed) {
  std::vector<std::string_view> args = {"UNPREFIXED=bad", "--NO_EQUALS"};
  SetTestArguments(args);
  std::string value = "x";
  EXPECT_NONFATAL_FAILURE(value = RequiredArgument("UNPREFIXED"), "is not set");
  EXPECT_EQ(value, "");
  value = "x";
  EXPECT_NONFATAL_FAILURE(value = RequiredArgument("NO_EQUALS"), "is not set");
  EXPECT_EQ(value, "");
  value = "x";
  EXPECT_NONFATAL_FAILURE(value = RequiredArgument("NO_SUCH_ARGUMENT"),
                          "is not set");
  EXPECT_EQ(value, "");
}

}  // namespace
