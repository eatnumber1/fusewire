// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// kernels: another architecture is one more kernel, with its own rows.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// splits strings into vectors on the heap for one given text only, which these
// tests do natively. None tried.
#include "proofs/kernels.h"

#include <string_view>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;

constexpr std::string_view kTable =
    "releases 6.18 6.18.1\nreleases 7.4\n"
    "6.18- b\n"
    "7.4- d\n";
constexpr Release kFirst = {.version = 6, .minor = 18};
constexpr Release kSecond = {.version = 6, .minor = 18, .patch = 1};
constexpr Release kLast = {.version = 7, .minor = 4};

TEST(KernelsTest, AnArchitectureHasTheRowsOfX8664ButForItsOwn) {
  EXPECT_THAT(
      KernelsOf(kTable,
                "# - a comment\n6.18 arm64\n6.18 mips\n- 6.18 b\n+ 6.18 c\n"
                "+ 6.18 a\n- 6.18 f.c:g asks `c`\n+ 6.18 f.c:g asks `d`\n7.4 "
                "mips\n- 7.4 d\n"),
      IsOkAndHolds(ElementsAre(
          ReleaseTable{.releases = {kFirst, kSecond}, .rows = {"b"}},
          ReleaseTable{.releases = {kLast}, .rows = {"b", "d"}},
          ReleaseTable{.releases = {kFirst}, .rows = {"b"}},
          ReleaseTable{.releases = {kFirst}, .rows = {"a", "c"}},
          ReleaseTable{.releases = {kLast}, .rows = {"b"}})));
}

TEST(KernelsTest, AFileThatIsNotOfTheTableIsAnError) {
  for (std::string_view architectures :
       {"", "# none\n", "- 6.18 b\n", "6.19 mips\n", "6.18\n",
        "6.18 mips\n- 6.18 d\n", "6.18 mips\n- 7.4 b\n", "mips\n"}) {
    EXPECT_THAT(KernelsOf(kTable, architectures),
                StatusIs(absl::StatusCode::kInvalidArgument))
        << architectures;
  }
}

}  // namespace
}  // namespace dcfs
