// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/configuration.h"

#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/bundle.h"
#include "kernel/extract/gather.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;

// The files of a kernel whose fs/fuse is compiled with `flags`.
Files Kernel(std::string_view flags) {
  return {{std::string(kCommandsName),
           absl::StrCat("clang ", flags,
                        " -c -o fs/fuse/inode.o /linux/fs/fuse/inode.c\n")},
          {"/build/include/generated/autoconf.h",
           "/* made by Kconfig */\n#define CONFIG_FUSE_FS 1\n"
           "#define CONFIG_CUSE_MODULE 1\n#define CONFIG_NAME \"a b\"\n"
           "#define CONFIG_OTHER 1\n"},
          {"/linux/fs/fuse/inode.c",
           "#ifdef CONFIG_FUSE_FS\n#if IS_REACHABLE(CONFIG_DEV_DAX_FSDEV)\n"
           "MY_CONFIG_LOCAL CONFIG_NAME"},
          {"/linux/fs/fuse/fuse_i.h", "CONFIG_CUSE_MODULE\n"},
          {"/linux/fs/open.c", "#ifdef CONFIG_OTHER\n"}};
}

// No proof: a text in a header has no model to prove against. None tried.
TEST(ConfigurationTest, EachOptionThatFsFuseNamesHasARow) {
  EXPECT_THAT(
      ConfigurationRows("7.4", Kernel("-Wall")),
      IsOkAndHolds(ElementsAre(
          "7.4 config CONFIG_CUSE | is a module: 1 to IS_ENABLED and "
          "IS_MODULE, and not set to IS_REACHABLE, IS_BUILTIN and #ifdef",
          "7.4 config CONFIG_DEV_DAX_FSDEV | is not set",
          "7.4 config CONFIG_FUSE_FS | is 1",
          "7.4 config CONFIG_NAME | is \"a b\"")));
}

// No proof: a text in a header has no model to prove against. None tried.
TEST(ConfigurationTest, WhereTheAnswerIsNotThatOfTheBuildItIsAnError) {
  EXPECT_THAT(ConfigurationRows("7.4", Kernel("-DMODULE")),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("fs/fuse of 7.4 is a module")));
  EXPECT_THAT(ConfigurationRows("7.4", {{"/linux/autoconf.h", ""}}),
              StatusIs(absl::StatusCode::kNotFound,
                       HasSubstr("7.4 has no autoconf.h")));
  Files unbuilt = Kernel("");
  unbuilt.erase(std::string(kCommandsName));
  EXPECT_THAT(ConfigurationRows("7.4", unbuilt), Not(IsOk()));
}

// No proof: a text in a header has no model to prove against. None tried.
TEST(ConfigurationTest, AnOptionInAFormThatIsNotKnownIsAnError) {
  for (std::string_view line :
       {"#define CONFIG_NAME", "#define CONFIG_NAME ", "#undef CONFIG_NAME",
        "#define CONFIG_NAME(x) 1", "# define CONFIG_NAME 1"}) {
    Files files = Kernel("");
    absl::StrAppend(&files["/build/include/generated/autoconf.h"], line, "\n");
    EXPECT_THAT(ConfigurationRows("7.4", files),
                StatusIs(absl::StatusCode::kUnimplemented,
                         HasSubstr(absl::StrCat("what `", line, "` sets"))))
        << line;
  }
}

}  // namespace
}  // namespace dcfs
