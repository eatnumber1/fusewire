// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Test main that records `--NAME=VALUE` command-line arguments after gtest's.
#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "bedrock/span_of.h"
#include "fusewire/testonly/test_arguments.h"
#include "gtest/gtest.h"

int main(int argc, char *absl_nonnull *absl_nonnull argv) {
  testing::InitGoogleTest(&argc, argv);
  std::span<char *> all = dcfs::SpanOf(argv, static_cast<size_t>(argc));
  std::vector<std::string_view> args;
  for (std::string_view arg : all.subspan(1)) {
    args.push_back(arg);
  }
  dcfs::SetTestArguments(args);
  return RUN_ALL_TESTS();
}
