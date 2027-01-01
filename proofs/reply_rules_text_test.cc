// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// reply_rules_text: a rule it cannot read is an error, not a smaller header.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// splits strings into sets on the heap for one given text only, which these
// tests do natively. None tried. That the header is right is the proof's to
// find (harness_reply.cc).
#include "proofs/reply_rules_text.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_arguments.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;

absl::StatusOr<std::string> HeaderOfText(std::string_view file) {
  ASSIGN_OR_RETURN(std::vector<ReleaseTable> tables, SplitTables(file));
  return ReplyRulesHeader(tables);
}

constexpr std::string_view kRefuses =
    "then returns -EINVAL | else goes on<END>";
constexpr std::string_view kInterrupts =
    "`oh.unique & FUSE_INT_REQ_BIT`, which is `oh.unique & (1ULL << 0)`";

// A row of the write of an answer, of `releases`. <END> in `rest` is what a row
// says of the functions that a request's `end` is given.
std::string Row(std::string_view rest, std::string_view releases = "6.18-") {
  return absl::StrCat(
      releases, " fs/fuse/dev.c:fuse_dev_do_write reply#1 if ",
      absl::StrReplaceAll(
          rest, {{"<END>", ", and what fuse_args.end calls may refuse too"}}),
      " | for=write\n");
}

std::string Length(std::string_view releases = "6.18-") {
  return Row(absl::StrCat("`oh.len != nbytes` | ", kRefuses), releases);
}

// The header for two releases that have `rows`, and a refusal each.
absl::StatusOr<std::string> HeaderOf(std::string_view rows) {
  return HeaderOfText(
      absl::StrCat("releases 6.18\nreleases 7.4\n", Length(), rows));
}

auto IsRefused(std::string_view why) {
  return StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(why));
}

TEST(ReplyRulesTextTest, EachConditionOfAnyKernelIsInTheHeaderOnce) {
  EXPECT_THAT(
      HeaderOf(absl::StrCat(
          "# fs/fuse/dev.c:fuse_dev_do_write reply#N: a comment\n",
          Row(absl::StrCat("`oh.error <= -ERESTARTSYS`, which is "
                           "`oh.error <= -512` where not `!oh.unique` | ",
                           kRefuses),
              "7.4-"),
          Row("`fpq->connected` where not `!oh.unique` | then goes on<END> | "
              "else returns -ENOENT"),
          "6.18- rule other | fs/fuse/dir.c:other | words\n",
          "6.18- fs/fuse/dev.c:fuse_dev_do_write other#1 | words\n",
          "6.18- fs/fuse/dir.c:other reply#1 if `x` | then returns 0 | else "
          "goes on\n")),
      IsOkAndHolds(
          AllOf(HasSubstr("bool, 3> WriteRefusalsOfAnyKernel("),
                HasSubstr("      !(!oh.unique) && !(fpq->connected),\n"
                          "      !(!oh.unique) && (oh.error <= -512),\n"
                          "      (oh.len != nbytes),\n"))));
}

// A notification is no answer, and what is asked of it is left out. What tells
// one from a request's is given if each kernel has it.
TEST(ReplyRulesTextTest, WhatIsOfNoRequestIsSoToEveryKernel) {
  std::string notification =
      Row(absl::StrCat("`!ready` where `!oh.unique` | ", kRefuses));
  std::string interrupt =
      absl::StrCat("`nbytes != sizeof(struct fuse_out_header)` where ",
                   kInterrupts, ", not `!oh.unique` | ", kRefuses);
  EXPECT_THAT(
      HeaderOf(absl::StrCat(notification, Row(interrupt))),
      IsOkAndHolds(AllOf(
          HasSubstr("return ((!oh.unique) || (oh.unique & (1ULL << 0)));"),
          HasSubstr("(oh.unique & (1ULL << 0)) && !(!oh.unique) && "
                    "(nbytes != sizeof(struct fuse_out_header))"),
          Not(HasSubstr("ready")))));
  // One release that differs is enough. It may say it of the others alone.
  EXPECT_THAT(
      HeaderOf(absl::StrCat(
          Row(interrupt, "7.4-"),
          Row(absl::StrCat("`!req` where not `!oh.unique` | ", kRefuses),
              "6.18"))),
      IsOkAndHolds(
          HasSubstr("return ((!oh.unique) || (oh.unique & (1ULL << 0))) &&\n"
                    "         ((!oh.unique));")));
  EXPECT_THAT(HeaderOf(""), IsOkAndHolds(HasSubstr("return (false);")));
}

TEST(ReplyRulesTextTest, ARowOfAnotherFormIsAnError) {
  for (std::string_view rest :
       {"`nbytes`, or `req` | then returns -EINVAL | else goes on<END>",
        "nbytes | then returns -EINVAL | else goes on<END>",
        "`nbytes` where req | then returns -EINVAL | else goes on<END>",
        "`nbytes` | then returns -EINVAL or waits | else goes on<END>",
        "`nbytes` | then returns -EINVAL | else waits<END>"}) {
    EXPECT_THAT(HeaderOf(Row(rest)), IsRefused("cannot read")) << rest;
  }
  for (std::string_view rest :
       {"`nbytes` | then returns -EINVAL | else goes on",
        "`nbytes` | then returns -EINVAL, and waits | else goes on<END>",
        "`nbytes` | then returns -EINVAL<END> | else goes on, and waits"}) {
    EXPECT_THAT(HeaderOf(Row(rest)), IsRefused("something else of the"))
        << rest;
  }
  EXPECT_THAT(HeaderOf(absl::StrReplaceAll(Length(), {{" if ", " holds if "}})),
              IsRefused("cannot read"));
}

// One whose checks moved into a function of their own, say.
TEST(ReplyRulesTextTest, AReleaseThatLacksARowIsAnError) {
  EXPECT_THAT(HeaderOfText(absl::StrCat("releases 6.18\nreleases 7.4\n",
                                        Length("6.18"))),
              IsRefused("7.4 refuses no answer"));
  EXPECT_THAT(HeaderOfText(""), IsRefused("no kernel"));
}

TEST(ReplyRulesTextTest, AConditionOfWhatIsNotKnownIsAnError) {
  for (std::string_view rest :
       {"`!fch->ready` | then returns -EINVAL | else goes on<END>",
        "`nbytes > MOST` | then goes on<END> | else returns -EINVAL",
        "`req` where not `oh.flags` | then returns -EINVAL | else goes "
        "on<END>"}) {
    EXPECT_THAT(HeaderOf(Row(rest)), IsRefused("was not written for")) << rest;
  }
}

// A side that refuses at times is as the rows that stand under it.
TEST(ReplyRulesTextTest, AnErrorWithNoReasonIsAnError) {
  std::string at_times =
      Row("`oh.error` | then returns -EINVAL or 0 or goes on<END> | else goes "
          "on<END>");
  EXPECT_THAT(HeaderOf(at_times), IsRefused("no row says when"));
  for (const auto &[where, is_reason] :
       std::vector<std::pair<std::string_view, bool>>{
           {"`oh.error`", true}, {"not `oh.error`", false}}) {
    auto header = HeaderOf(
        absl::StrCat(at_times, Row(absl::StrCat("`nbytes != sizeof(oh)` where ",
                                                where, " | ", kRefuses))));
    EXPECT_EQ(header.ok(), is_reason) << header.status();
  }
}

// What a person has read of the kernels in the table. A row that one release
// has no more, by a change of Linux or of the extractor, changes the releases
// of a line here; one that they all lack takes the line away.
TEST(ReplyRulesTextTest, TheKernelsRefuseWhatAPersonHasRead) {
  ASSERT_OK_AND_ASSIGN(std::string table,
                       ReadFileToString(RequiredArgument("TABLE")));
  EXPECT_THAT(RefusalsByRelease(table),
              IsOkAndHolds(ElementsAre(
                  "6.18- !(!oh.unique) && !(fpq->connected)"
                  " | -ENOENT",
                  "6.18- !(!oh.unique) && !(oh.unique & (1ULL << 0)) && "
                  "(!fpq->connected) | -ENOENT",
                  "6.18- !(!oh.unique) && !(oh.unique & (1ULL << 0)) && "
                  "(oh.error) | -EINVAL or -ENOENT at times",
                  "6.18- !(!oh.unique) && (!req) | -ENOENT",
                  "6.18- !(!oh.unique) && (oh.error <= -512 || "
                  "oh.error > 0) | -EINVAL",
                  "6.18- (nbytes < sizeof(struct fuse_out_header)) | "
                  "-EINVAL",
                  "6.18- (oh.error) && !(!oh.unique) && "
                  "!(oh.unique & (1ULL << 0)) && "
                  "(nbytes != sizeof(oh)) | -EINVAL or -ENOENT",
                  "6.18- (oh.len != nbytes) | -EINVAL",
                  "6.18- (oh.unique & (1ULL << 0)) && !(!oh.unique) && "
                  "(nbytes != sizeof(struct fuse_out_header)) | -EINVAL")));
}

TEST(ReplyRulesTextTest, ARuleThatAPersonReadIsAnError) {
  EXPECT_THAT(
      HeaderOf(
          "6.18- rule a-rule | f.c:g? fs/fuse/dev.c:fuse_dev_do_write | w\n"),
      IsRefused("that a person read"));
}

}  // namespace
}  // namespace dcfs
