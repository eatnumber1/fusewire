// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// enosys_text: what one release does otherwise is not every kernel's, and a row
// it cannot read is an error.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// splits strings into sets on the heap for one given text only, which these
// tests do natively. None tried.
#include "proofs/enosys_text.h"

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::HasSubstr;

absl::StatusOr<std::string> HeaderOfText(std::string_view file) {
  ASSIGN_OR_RETURN(std::vector<ReleaseTable> tables, SplitTables(file));
  return AfterEnosysHeader(tables);
}

constexpr std::string_view kFlush =
    "fs/fuse/file.c:fuse_flush | FUSE_FLUSH | sent no more, by "
    "fuse_conn.no_flush=1 | then returns 0 | later returns 0";
constexpr std::string_view kPoll =
    "fs/fuse/file.c:fuse_file_poll | FUSE_POLL | sent no more, by "
    "fuse_conn.no_poll=1 | then returns 325 | later returns 325";
constexpr std::string_view kFlushAlone = "return opcode == FUSE_FLUSH;";

std::string Row(std::string_view rest, std::string_view releases = "6.18-") {
  return absl::StrCat(releases, " enosys ", rest, "\n");
}

// The header for two releases that stop FUSE_FLUSH, and have `rows`.
absl::StatusOr<std::string> HeaderOf(std::string_view rows) {
  return HeaderOfText(
      absl::StrCat("releases 6.18\nreleases 7.4\n", Row(kFlush), rows));
}

auto IsRefused(std::string_view why) {
  return StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(why));
}

TEST(EnosysTextTest, WhatEachReleaseStopsIsInTheHeader) {
  EXPECT_THAT(
      HeaderOf(absl::StrCat(
          Row(kPoll), Row("fs/fuse/dev.c:fuse_dev_do_write | `oh.error == "
                          "-ENOSYS` | after asking `err` | then `a = 1`"))),
      IsOkAndHolds(HasSubstr("return opcode == FUSE_FLUSH ||\n"
                             "         opcode == FUSE_POLL;")));
}

TEST(EnosysTextTest, WhatOneReleaseSendsAgainIsNotEveryKernels) {
  // Either release may be the one that does not say it.
  EXPECT_THAT(HeaderOf(Row(kPoll, "6.18")),
              IsOkAndHolds(HasSubstr(kFlushAlone)));
  EXPECT_THAT(HeaderOf(Row(kPoll, "7.4-")),
              IsOkAndHolds(HasSubstr(kFlushAlone)));
  // Another function of one release sends it again.
  EXPECT_THAT(
      HeaderOf(absl::StrCat(
          Row(kPoll),
          Row("asked by nobody | FUSE_POLL,FUSE_READ | sent again", "7.4-"))),
      IsOkAndHolds(HasSubstr(kFlushAlone)));
  // Another function may start it again.
  EXPECT_THAT(HeaderOf(Row(absl::StrCat(kPoll, " | set by=fs/fuse/a.c:b"))),
              IsOkAndHolds(HasSubstr(kFlushAlone)));
}

TEST(EnosysTextTest, ARowOfAnotherFormIsAnError) {
  for (std::string_view rest :
       {"fs/fuse/a.c:b", "fs/fuse/a.c:b | FUSE_POLL",
        "fs/fuse/a.c:b | FUSE_POLL | sent twice | then returns 0",
        "fs/fuse/a.c:b | poll | sent again | then returns 0",
        "fs/fuse/a.c:b | FUSE_POLL,FUSE_READ | sent no more, by a.b=1"}) {
    EXPECT_THAT(HeaderOf(Row(rest)), IsRefused("cannot read")) << rest;
  }
}

TEST(EnosysTextTest, AReleaseThatStopsNoRequestIsAnError) {
  EXPECT_THAT(HeaderOfText(absl::StrCat("releases 6.18\nreleases 7.4\n",
                                        Row(kFlush, "6.18"))),
              IsRefused("7.4 stops no request"));
  EXPECT_THAT(
      HeaderOfText(absl::StrCat("releases 6.18\nreleases 7.4\n",
                                Row(kFlush, "6.18"), Row(kPoll, "7.4-"))),
      IsRefused("by each kernel"));
  EXPECT_THAT(HeaderOfText(""), IsRefused("no kernel"));
}

}  // namespace
}  // namespace dcfs
