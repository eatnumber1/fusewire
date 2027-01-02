// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Each list has each row of its kind that table.txt has, and no other: a kernel
// with one more fails here, until the extractor follows it or a line says why
// not.
//
// No proof: the texts of two files have no model to prove against. None tried.
#include "kernel/extract/listed_rows.h"

#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_arguments.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::HasSubstr;

std::string Read(std::string_view argument) {
  absl::StatusOr<std::string> text =
      ReadFileToString(RequiredArgument(argument));
  EXPECT_THAT(text, IsOk());
  return text.ok() ? *std::move(text) : "";
}

TEST(ListedRowsTest, EachRowHasAReasonAndNoOther) {
  auto in_table = RowsOfKind(Read("TABLE"), "unfollowed");
  ASSERT_THAT(in_table, IsOk());
  EXPECT_THAT(RowsWithReasons(Read("STORES")), IsOkAndHolds(*in_table));
}

TEST(ListedRowsTest, WhatIsNotReadIsRefused) {
  for (std::string_view line : {"a form", "a form | inode.flags | "}) {
    EXPECT_THAT(RowsWithReasons(line),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(line)))
        << line;
  }
  // A row of a table that has no release.
  EXPECT_THAT(RowsOfKind("a\n", "a"),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

}  // namespace
}  // namespace dcfs
