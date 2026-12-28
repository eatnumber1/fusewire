// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The list FACT_CASES, which other projects read, has each case of the tests
// SOURCES and the kernels that they run on: //kernel:fact_cases.txt, and
// //fusewire:loop_cases.txt.
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/btree_set.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_environment.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::testing::IsEmpty;
using ::testing::Not;

std::string Contents(const std::string &path) {
  absl::StatusOr<std::string> text = ReadFileToString(path);
  EXPECT_THAT(text, absl_testing::IsOk()) << path;
  return text.ok() ? *text : "";
}

// The cases that `text`, the source of a test, defines, as `Suite.Case`.
std::vector<std::string> CasesOf(std::string_view text) {
  std::vector<std::string> cases;
  while (!text.empty()) {
    std::string_view line = text.substr(0, text.find('\n'));
    if (absl::StartsWith(line, "TEST(") || absl::StartsWith(line, "TEST_F(") ||
        absl::StartsWith(line, "TEST_P(")) {
      // The arguments may go on to the next line.
      std::string_view arguments = text.substr(text.find('(') + 1);
      std::vector<std::string_view> names = absl::StrSplit(
          arguments.substr(0, arguments.find(')')), absl::MaxSplits(',', 1));
      EXPECT_EQ(names.size(), 2u) << line;
      cases.push_back(absl::StrCat(absl::StripAsciiWhitespace(names[0]), ".",
                                   absl::StripAsciiWhitespace(names.back())));
    }
    text.remove_prefix(line.size() == text.size() ? line.size()
                                                  : line.size() + 1);
  }
  return cases;
}

TEST(FactCasesTest, TheListHasEachCaseAndTheKernels) {
  std::string list = RequiredVariable("FACT_CASES");
  absl::btree_set<std::string> cases;
  std::vector<std::string> sources =
      absl::StrSplit(RequiredVariable("SOURCES"), ' ');
  for (const std::string &source : sources) {
    std::vector<std::string> defined = CasesOf(Contents(source));
    EXPECT_THAT(defined, Not(IsEmpty())) << source;
    for (const std::string &name : defined) {
      // googletest never runs one, so nobody may rely on it.
      EXPECT_FALSE(absl::StrContains(name, "DISABLED_")) << name;
      EXPECT_TRUE(cases.insert(name).second) << "two cases " << name;
    }
  }
  std::string expected = absl::StrCat("kernels ", RequiredVariable("KERNELS"),
                                      "\n", absl::StrJoin(cases, "\n"), "\n");

  std::vector<std::string> listed =
      absl::StrSplit(Contents(list), '\n');
  std::erase_if(listed, [](const std::string &line) {
    return absl::StartsWith(line, "#");
  });
  EXPECT_EQ(absl::StrJoin(listed, "\n"), expected)
      << "fix: put these lines under the comment of " << list << ":\n"
      << expected;
}

}  // namespace
}  // namespace dcfs
