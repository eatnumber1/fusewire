// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// init_answer_text: what one release refuses or takes is in the header, and
// what the answer does not decide never makes it less.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// splits strings into sets on the heap for one given text only, which these
// tests do natively. None tried. That the header is right of fusewire's answer
// is the proof's to find (harness_init.cc).
#include "proofs/init_answer_text.h"

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::HasSubstr;
using ::testing::Not;

absl::StatusOr<std::string> HeaderOfText(std::string_view file) {
  ASSIGN_OR_RETURN(std::vector<ReleaseTable> tables, SplitTables(file));
  return InitAnswerHeader(tables);
}

std::string Row(std::string_view rest, std::string_view releases = "6.18-") {
  return absl::StrCat(releases, " init sets fs/fuse/inode.c:reply | ", rest,
                      "\n");
}

// Two releases that refuse another major and take each limit.
std::string Table(std::string_view rows = "") {
  return absl::StrCat(
      "releases 6.18\nreleases 7.4\n",
      Row("fuse_conn.conn_error=1 | if (error) || (fuse_init_out.major != "
          "FUSE_KERNEL_VERSION)"),
      Row("fuse_conn.a=fuse_init_out.congestion_threshold | if "
          "fuse_init_out.congestion_threshold"),
      Row("fuse_conn.b=fuse_init_out.max_background | if "
          "fuse_init_out.max_background"),
      Row("fuse_conn.c=narrow (fuse_init_out.request_timeout * HZ) | if "
          "fuse_init_out.request_timeout"),
      rows);
}

auto IsRefused(std::string_view why) {
  return StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(why));
}

TEST(InitAnswerTextTest, WhatOneReleaseRefusesIsInTheHeader) {
  EXPECT_THAT(
      HeaderOfText(Table()),
      IsOkAndHolds(HasSubstr("return (out.major != FUSE_KERNEL_VERSION);")));
  EXPECT_THAT(
      HeaderOfText(
          Table(Row("fuse_conn.conn_error=1 | if !FUSE_POSIX_ACL && "
                    "!fuse_conn.default_permissions && FUSE_ALLOW_IDMAP && "
                    "6 <= fuse_init_out.minor",
                    "7.4-"))),
      IsOkAndHolds(HasSubstr(
          "return ((FlagsTakenOf(out) & FUSE_POSIX_ACL) == 0 && "
          "(FlagsIn(out) & FUSE_ALLOW_IDMAP) != 0 && 6 <= out.minor) ||\n"
          "         (out.major != FUSE_KERNEL_VERSION);")));
}

TEST(InitAnswerTextTest, WhatIsMadeOfALimitIsInTheHeader) {
  EXPECT_THAT(HeaderOfText(Table()),
              IsOkAndHolds(HasSubstr("return (out.max_background != 0);")));
  // What the kernel has in place of a limit that is too large.
  EXPECT_THAT(
      HeaderOfText(Table(Row(
          "fuse_conn.b=max_user_bgreq | if (fuse_init_out.max_background && "
          "fuse_init_out.max_background > max_user_bgreq && "
          "fuse_init_out.minor >= 13) || (fuse_init_out.max_background)"))),
      IsOkAndHolds(
          HasSubstr("return (out.max_background != 0) ||\n"
                    "         (out.max_background != 0 && out.minor >= 13);")));
  // Its own, where the answer has none.
  EXPECT_THAT(
      HeaderOfText(Table(
          Row("fuse_conn.b=12 | if (fuse_init_out.minor < 9) || "
              "(fuse_init_out.max_background && fuse_init_out.minor < 8)"))),
      IsOkAndHolds(
          AllOf(Not(HasSubstr("out.minor < 9")), HasSubstr("out.minor < 8"))));
  EXPECT_THAT(HeaderOfText(Table(Row(
                  "fuse_conn.b=max_user_bgreq | if "
                  "!fuse_init_out.max_background && fuse_init_out.minor < 9"))),
              IsOkAndHolds(Not(HasSubstr("out.minor < 9"))));
}

TEST(InitAnswerTextTest, WhatTheAnswerDoesNotDecideMayHold) {
  for (std::string_view when :
       {"always", "if capable(CAP_SYS_ADMIN)", "if (FUSE_A | FUSE_B)",
        "if fuse_init_out.max_background & 1",
        "if fuse_init_out.max_background <= max_user_bgreq"}) {
    EXPECT_THAT(HeaderOfText(Table(Row(absl::StrCat(
                    "fuse_conn.b=fuse_init_out.max_background | ", when)))),
                IsOkAndHolds(HasSubstr("return (out.max_background != 0) ||\n"
                                       "         (true);")))
        << when;
  }
}

TEST(InitAnswerTextTest, ARowOfAnotherFormIsAnError) {
  for (std::string_view rest :
       {"fuse_conn.b=1", "fuse_conn.b | if error", "fuse_conn.b=1 | if "}) {
    EXPECT_THAT(HeaderOfText(Table(Row(rest))), IsRefused("cannot read"))
        << rest;
  }
}

// The header where 7.4 lacks the rows of Table() that begin with `row`.
absl::StatusOr<std::string> HeaderWithoutIn74(std::string_view row) {
  constexpr std::string_view kFunction = "init sets fs/fuse/inode.c:reply | ";
  return HeaderOfText(
      absl::StrReplaceAll(Table(), {{absl::StrCat("6.18- ", kFunction, row),
                                     absl::StrCat("6.18 ", kFunction, row)}}));
}

TEST(InitAnswerTextTest, AReleaseThatLacksARowIsAnError) {
  EXPECT_THAT(HeaderWithoutIn74("fuse_conn.conn_error"),
              IsRefused("7.4 refuses no answer"));
  EXPECT_THAT(HeaderWithoutIn74("fuse_conn.a="),
              IsRefused("7.4 never takes fuse_init_out.congestion_threshold"));
  EXPECT_THAT(HeaderWithoutIn74("fuse_conn.c="),
              IsRefused("7.4 never takes fuse_init_out.request_timeout"));
  EXPECT_THAT(HeaderOfText(""), IsRefused("no kernel"));
}

}  // namespace
}  // namespace dcfs
