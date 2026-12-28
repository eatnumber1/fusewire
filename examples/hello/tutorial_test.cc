// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The C++ that docs/tutorial.md shows is the example's own. No proof: it is
// about two texts, not about what code does.

#include <string>
#include <string_view>

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/whole_file.h"
#include "gtest/gtest.h"

namespace hello {
namespace {

TEST(TutorialTest, ShowsTheCodeOfTheExample) {
  std::string code;
  for (std::string_view name : {"hello.h", "hello.cc", "main.cc"}) {
    ASSERT_OK_AND_ASSIGN(
        std::string text,
        bedrock::ReadFileToString(absl::StrCat("examples/hello/", name)));
    absl::StrAppend(&code, text);
  }
  ASSERT_OK_AND_ASSIGN(std::string page,
                       bedrock::ReadFileToString("docs/tutorial.md"));
  int shown = 0;
  // Every second part is what stands between two fences.
  for (std::string_view part : absl::StrSplit(page, "```")) {
    if (!absl::ConsumePrefix(&part, "cpp\n")) continue;
    ++shown;
    EXPECT_TRUE(absl::StrContains(code, part)) << part;
  }
  EXPECT_GT(shown, 0);
}

}  // namespace
}  // namespace hello
