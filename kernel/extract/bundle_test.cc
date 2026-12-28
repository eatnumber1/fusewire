// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/bundle.h"

#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

TEST(BundleTest, WhatWasBundledComesBack) {
  Files files = {{"unit/a.c", "int a;\n"},
                 {"unit/b.c", ""},
                 {"unit/c.c", "unit/a.c 3\nab"}};
  EXPECT_EQ(Bundled(files),
            "unit/a.c 7\nint a;\nunit/b.c 0\nunit/c.c 13\nunit/a.c 3\nab");
  EXPECT_THAT(Unbundled(Bundled(files)), IsOkAndHolds(files));
  EXPECT_THAT(Unbundled(""), IsOkAndHolds(IsEmpty()));
}

TEST(BundleTest, ATextThatIsCutOrIsNoBundleIsAnError) {
  for (std::string_view text :
       {"a.c 3\nab", "a.c 3", "a.c", "a.c\nab", "a.c x\nab", "a.c -1\nab"}) {
    EXPECT_THAT(Unbundled(text),
                StatusIs(absl::StatusCode::kDataLoss, HasSubstr("a.c")))
        << text;
  }
}

}  // namespace
}  // namespace dcfs
