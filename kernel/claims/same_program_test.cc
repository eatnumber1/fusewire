// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The proofs of this package are of some releases. The others have the same
// program, as what the prover reads of it: the functions, and where each field
// is that they use. So the proofs are of them too.
//
// No proof, and none tried: this compares files. That two programs are equal
// as text needs no solver.
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/btree_set.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_arguments.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

std::vector<std::string> Paths(std::string_view argument) {
  return absl::StrSplit(RequiredArgument(argument), ' ', absl::SkipEmpty());
}

TEST(SameProgramTest, EachReleaseHasTheProgramOfAProvenOne) {
  absl::btree_set<std::string> proven;
  for (const std::string &path : Paths("PROVEN")) {
    ASSERT_OK_AND_ASSIGN(std::string program, ReadFileToString(path));
    EXPECT_THAT(program, testing::HasSubstr(absl::StrCat(
                             "@", RequiredArgument("FUNCTION"), "(")));
    EXPECT_TRUE(proven.insert(program).second)
        << path << " is in PROVEN beside one with the same program";
  }
  for (const std::string &path : Paths("PROGRAMS")) {
    ASSERT_OK_AND_ASSIGN(std::string program, ReadFileToString(path));
    EXPECT_FALSE(proven.insert(program).second)
        << path << " is another program: add its release to PROVEN";
  }
}

}  // namespace
}  // namespace dcfs
