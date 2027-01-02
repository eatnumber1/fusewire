// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Who stores the file operations of an inode and of an open file, by the type
// of what they store in, is who the specification lists. That nothing else
// stores there is owed, and only in the forms that are named here.
//
// No proof of all: bedrock's who_stores_test was tried, and it takes more than
// 500 functions for granted that go on by a number of bytes. So this reads the
// report that it makes, for what is known in it.
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/btree_set.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_arguments.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

TEST(StoresTest, TheListIsWholeButForWhatIsOwed) {
  ASSERT_OK_AND_ASSIGN(std::string report,
                       ReadFileToString(RequiredArgument("REPORT")));
  std::vector<std::string_view> lines =
      absl::StrSplit(report, '\n', absl::SkipEmpty());
  ASSERT_FALSE(lines.empty());
  // Else the lines after it say who is in no line, or should not be in one.
  EXPECT_EQ(lines.front(), "same") << report.substr(0, report.find("change:"));
  absl::btree_set<std::string_view> owed;
  for (std::string_view line : lines) {
    if (!absl::ConsumePrefix(&line, "pair: ")) continue;
    owed.insert(line.substr(0, line.find(' ')));
  }
  EXPECT_THAT(owed, testing::IsSubsetOf({"assembly", "assembly_of_files",
                                         "bytes", "clear", "copy", "names",
                                         "objects", "outside", "starts"}));
}

// A bundle has a line `/linux/NAME SIZE` before each file
// (//kernel/extract:bundle.h).
TEST(StoresTest, EachSourceOfExt4IsRead) {
  ASSERT_OK_AND_ASSIGN(std::string bundle,
                       ReadFileToString(RequiredArgument("BUNDLE")));
  absl::btree_set<std::string_view> there;
  for (std::string_view line : absl::StrSplit(bundle, '\n')) {
    std::vector<std::string_view> words = absl::StrSplit(line, ' ');
    std::string_view name = words.front();
    int size = 0;
    if (words.size() == 2 && absl::ConsumePrefix(&name, "/linux/") &&
        absl::StartsWith(name, "fs/ext4/") && absl::EndsWith(name, ".c") &&
        absl::SimpleAtoi(words[1], &size)) {
      there.insert(name);
    }
  }
  std::string sources = RequiredArgument("SOURCES");
  absl::btree_set<std::string_view> read =
      absl::StrSplit(sources, ' ', absl::SkipEmpty());
  absl::erase_if(read, [](std::string_view name) {
    return !absl::StartsWith(name, "fs/ext4/");
  });
  EXPECT_EQ(there, read);
}

}  // namespace
}  // namespace dcfs
