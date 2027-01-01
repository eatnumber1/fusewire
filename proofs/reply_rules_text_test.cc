// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// reply_rules_text: a rule it cannot read is an error, not a smaller header.
#include "proofs/reply_rules_text.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::HasSubstr;

constexpr std::string_view kEnds =
    " | then returns -EINVAL | else goes on<END>";

// A row of the write of an answer, whose text after `reply#N` is `rest` but for
// <END>: what it says of the functions that a request's `end` is given.
std::string Row(std::string_view kernel, std::string_view rest) {
  return absl::StrCat(
      kernel, " fs/fuse/dev.c:fuse_dev_do_write reply#",
      absl::StrReplaceAll(
          rest, {{"<END>", ", and what fuse_args.end calls may refuse too"}}),
      "\n");
}

// The condition of the answers to an INTERRUPT.
std::string OfInterrupts(std::string_view kernel) {
  return Row(
      kernel,
      absl::StrCat("4 if `nbytes != sizeof(struct fuse_out_header)` where "
                   "`oh.unique & FUSE_INT_REQ_BIT`, which is `oh.unique & "
                   "(1ULL << 0)`, not "
                   "`!oh.unique`",
                   kEnds));
}

// The rows a kernel must have beside its conditions of every answer.
std::string KernelRows(std::string_view kernel) {
  constexpr std::string_view kGone =
      " | then returns -ENOENT | else goes on<END>";
  constexpr std::string_view kOfAnswers =
      "not `!oh.unique`, not `oh.unique & FUSE_INT_REQ_BIT`, which is "
      "`oh.unique & (1ULL << 0)`";
  return absl::StrCat(
      kernel, " op  3 FUSE_GETATTR | derived=1\n", OfInterrupts(kernel),
      Row(kernel,
          "5 if `fpq->connected` where not `!oh.unique` | then goes "
          "on<END> | else returns -ENOENT"),
      Row(kernel, absl::StrCat("6 if `!req` where not `!oh.unique`", kGone)),
      Row(kernel,
          absl::StrCat("7 if `oh.error` where ", kOfAnswers,
                       " | then returns -EINVAL or -ENOENT or 0 or goes "
                       "on<END> | else goes on<END>")),
      Row(kernel, absl::StrCat("8 if `nbytes != sizeof(oh)` where `oh.error`, ",
                               kOfAnswers,
                               " | then returns -EINVAL or -ENOENT<END> | "
                               "else goes on<END> | for=write")),
      Row(kernel, absl::StrCat("9 if `!fpq->connected` where ", kOfAnswers,
                               " | then returns -ENOENT<END> | else goes "
                               "on<END>")));
}

std::string Length(std::string_view kernel) {
  return Row(kernel, absl::StrCat("1 if `oh.len != nbytes`", kEnds));
}

TEST(ReplyRulesTextTest, EachConditionOfAnyKernelIsInTheHeaderOnce) {
  std::string table = absl::StrCat(
      "# fs/fuse/dev.c:fuse_dev_do_write reply#N: a comment\n",
      KernelRows("6.12"), Length("6.12"), KernelRows("7.3"), Length("7.3"),
      Row("7.3", absl::StrCat("2 if `oh.error <= -ERESTARTSYS`, which is "
                              "`oh.error <= -512` where not `!oh.unique`",
                              kEnds)),
      Row("7.3", absl::StrCat("3 if `!ready` where `!oh.unique`", kEnds)),
      "7.3 rule other | fs/fuse/dir.c:other | words\n",
      "7.3 fs/fuse/dev.c:fuse_dev_do_write other#1 | words\n",
      "7.3 fs/fuse/dir.c:other reply#1 if `x` | then returns 0 | else goes "
      "on\n");
  EXPECT_THAT(ReplyRulesHeader(table),
              IsOkAndHolds(AllOf(HasSubstr("bool, 2> WriteRefusals("),
                                 HasSubstr("      oh.error <= -512,\n"
                                           "      oh.len != nbytes,\n"))));
}

TEST(ReplyRulesTextTest, TheOneConditionOfAnInterruptsAnswerIsLeftOut) {
  std::string known = absl::StrCat(KernelRows("7.3"), Length("7.3"));
  EXPECT_THAT(ReplyRulesHeader(known),
              IsOkAndHolds(HasSubstr("bool, 1> WriteRefusals(")));
  EXPECT_THAT(ReplyRulesHeader(absl::StrCat(known, OfInterrupts("7.3"))),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("7.3 has not each condition once")));
  EXPECT_THAT(
      ReplyRulesHeader(absl::StrReplaceAll(known, {{OfInterrupts("7.3"), ""}})),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("7.3 has not each condition once")));
}

TEST(ReplyRulesTextTest, ARowOfAnotherFormIsAnError) {
  for (std::string_view rest :
       {"1 holds if `x` | then returns -EINVAL | else goes on",
        "1 if `x`, or `y` | then returns -EINVAL | else goes on",
        "1 if x | then returns -EINVAL | else goes on"}) {
    EXPECT_THAT(
        ReplyRulesHeader(absl::StrCat(KernelRows("7.3"), Row("7.3", rest))),
        StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("cannot read")))
        << rest;
  }
}

// One whose checks moved into a function of their own, say.
TEST(ReplyRulesTextTest, AKernelWithoutConditionsIsAnError) {
  EXPECT_THAT(ReplyRulesHeader(absl::StrCat(KernelRows("6.12"), Length("6.12"),
                                            KernelRows("7.4"))),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("7.4 has no condition")));
  EXPECT_THAT(
      ReplyRulesHeader("7.3 fs/fuse/dir.c:f reply#1 if `x`\n"),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("no kernel")));
}

// A refusal by another error, or of only some answers; or one that says nothing
// of the request's `end`.
TEST(ReplyRulesTextTest, ARuleTheProofWasNotWrittenForIsAnError) {
  for (std::string_view rest :
       {"1 if `x` | then returns -EIO | else goes on<END>",
        "1 if `x` | then goes on<END> | else returns -EINVAL",
        "1 if `x` where `y` | then returns -EINVAL | else goes on<END>",
        "1 if `x` where not `y` | then returns -EINVAL | else goes on<END>",
        "1 if `x` | then returns -EINVAL | else returns 0<END>",
        "1 if `x` | then returns -EINVAL | else goes on"}) {
    EXPECT_THAT(
        ReplyRulesHeader(absl::StrCat(KernelRows("7.3"), Row("7.3", rest))),
        StatusIs(absl::StatusCode::kInvalidArgument,
                 HasSubstr("was not written for")))
        << rest;
  }
}

// One that is known asks it of other answers, or comes to something else.
TEST(ReplyRulesTextTest, AKnownRuleThatIsNotAsItWasIsAnError) {
  std::string known = absl::StrCat(KernelRows("7.3"), Length("7.3"));
  for (const auto &[was, is] :
       std::vector<std::pair<std::string_view, std::string_view>>{
           {"`!req` where not `!oh.unique`", "`!req` where `oh.error`"},
           {"`!req` where not `!oh.unique`", "`!req`"},
           {"`!req` where not `!oh.unique` | then returns -ENOENT",
            "`!req` where not `!oh.unique` | then returns -EINVAL"},
           {"where `oh.error`, not", "where not"},
           {"what fuse_args.end calls", "what fuse_args.start calls"},
           {"| then returns -EINVAL or -ENOENT or 0 or goes on, and what "
            "fuse_args.end calls may refuse too | else goes on,",
            "| then goes on, and what fuse_args.end calls may refuse too | "
            "else returns -EINVAL or -ENOENT or 0 or goes on,"}}) {
    ASSERT_THAT(known, HasSubstr(was));
    EXPECT_THAT(ReplyRulesHeader(absl::StrReplaceAll(known, {{was, is}})),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("7.3 ")))
        << is;
  }
}

TEST(ReplyRulesTextTest, ARuleThatAPersonReadIsAnError) {
  EXPECT_THAT(
      ReplyRulesHeader(absl::StrCat(
          KernelRows("7.3"), Length("7.3"),
          "7.3 rule a-rule | f.c:g? fs/fuse/dev.c:fuse_dev_do_write | w\n")),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("that a person read")));
}

}  // namespace
}  // namespace dcfs
