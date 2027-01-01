// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What a fact of BUILD.bazel says of the gaps of kernel/extract/row_gaps.txt is
// what the rows that it reads have. Each kernel_fact and model_fact has one of
// these (facts.bzl), which gives it --FACT, --KIND, --OWED and --NOT_OWED, the
// ids, and --GAPS, the file.
// No proof: the texts of two files have no model to prove against. None tried.
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/str_split.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_arguments.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/row_gaps.h"
#include "proofs/fact_gaps.h"

namespace dcfs {
namespace {

using ::testing::IsEmpty;

std::vector<std::string> Ids(std::string_view argument) {
  return absl::StrSplit(RequiredArgument(argument), ',', absl::SkipEmpty());
}

TEST(FactSaysItsGapsTest, OwedOrNotOwed) {
  ASSERT_OK_AND_ASSIGN(std::string file,
                       ReadFileToString(RequiredArgument("GAPS")));
  ASSERT_OK_AND_ASSIGN(std::vector<RowGap> gaps, ReadRowGaps(file));
  ASSERT_OK_AND_ASSIGN(
      std::vector<std::string> wrong,
      WrongInWhatIsSaid(RequiredArgument("KIND"),
                        {.owed = Ids("OWED"), .not_owed = Ids("NOT_OWED")},
                        gaps));
  EXPECT_THAT(wrong, IsEmpty())
      << RequiredArgument("FACT")
      << "; fix: change `owed` or `not_owed` of that fact in its BUILD.bazel";
}

}  // namespace
}  // namespace dcfs
