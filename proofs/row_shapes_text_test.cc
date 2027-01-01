// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// row_shapes_text: a table it cannot read is an error, not a smaller header.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// splits strings into maps on the heap for one given text only, which these
// tests do natively. None tried. That the header is right is the proofs' to
// find, of every opcode (harness_ops.cc).
#include "proofs/row_shapes_text.h"

#include <linux/fuse.h>

#include <cstdint>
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

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::HasSubstr;
using ::testing::Not;

absl::StatusOr<std::string> HeaderOfText(std::string_view file,
                                         const InitAnswers &answers) {
  ASSIGN_OR_RETURN(std::vector<ReleaseTable> tables, SplitTables(file));
  return RowShapesHeader(tables, answers);
}

// A daemon of today, which grants all but the longer SETXATTR.
constexpr InitAnswers kAnswers = {.minor = 46,
                                  .granted = ~uint64_t{FUSE_SETXATTR_EXT}};

// What each release has beside what it sends.
constexpr char kCompat[] =
    "6.18- fs/fuse/dev.c:fuse_adjust_compat compat minor < 4;9;12\n";
constexpr char kMinor[] =
    "6.18- init sets fs/fuse/inode.c:f | fuse_conn.minor=fuse_init_out.minor | "
    "always\n";
constexpr char kSetxattrExt[] =
    "6.18- init sets fs/fuse/inode.c:f | fuse_conn.setxattr_ext=1 | if "
    "FUSE_SETXATTR_EXT && fuse_init_out.minor >= 6\n";

constexpr char kRing[] =
    "6.18- ring f.c:g | in_out=in.h | op_in=in_args[0], where it has a size | "
    "payload=in_args[1] and on, the last by pages | zero copy=-\n";

// The header for two releases that have `rows`, and the rows of each release.
absl::StatusOr<std::string> HeaderOf(std::string_view rows,
                                     const InitAnswers &answers = kAnswers) {
  return HeaderOfText(absl::StrCat("releases 6.18\nreleases 7.4\n", kCompat,
                                   kMinor, kRing, rows),
                      answers);
}

// The row of a function that sends `op` of `in`, of both releases.
std::string Row(std::string_view op, std::string_view in,
                std::string_view guard = "opaque",
                std::string_view releases = "6.18-") {
  return absl::StrCat(releases, " a.c:f#1 derived | via=x | op=", op,
                      " | in=", in, " | out=- | guard=", guard, "\n");
}

auto IsRefused(std::string_view why) {
  return StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(why));
}

constexpr char kGetattr[] = "3[FUSE_GETATTR]";
constexpr char kSetxattr[] = "21[FUSE_SETXATTR]";
constexpr char kWrite[] = "16[FUSE_WRITE]";
constexpr char kIoctl[] = "39[FUSE_IOCTL]";

TEST(RowShapesTextTest, ARowGivesAShapeAndAKernelsCallerFieldDoesNotHideIt) {
  std::string with_caller =
      "6.18- fs/fuse/dir.c:f#1 derived | via=x | caller=y | "
      "op=3[FUSE_GETATTR] | in=16[sizeof(inarg)] | out=- | guard=-\n";
  for (const std::string &rows :
       {Row(kGetattr, "16[sizeof(inarg)]"), with_caller}) {
    EXPECT_THAT(
        HeaderOf(rows),
        absl_testing::IsOkAndHolds(
            AllOf(HasSubstr("kFuseGetattrShape = {{"), HasSubstr(".size = 16"),
                  HasSubstr("case 3:  // FUSE_GETATTR\n"
                            "      return kFuseGetattrShape;"))));
  }
}

TEST(RowShapesTextTest, ARowTheParserRefusesIsAnError) {
  EXPECT_THAT(HeaderOf(Row(kGetattr, "bogus[x]")), IsRefused("refuses"));
}

TEST(RowShapesTextTest, ADerivedRowWithNoOpOrNoInIsAnError) {
  for (std::string_view row :
       {"6.18- f.c:f#1 derived | via=x | in=16[x] | out=- | guard=-\n",
        "6.18- f.c:f#1 derived | via=x | op=3[FUSE_X] | out=- | guard=-\n",
        "6.18- f.c:f#1 derived | via=x | op=3[FUSE_X] | in=16[x] | out=-\n",
        // An op without its brackets is no op.
        "6.18- f.c:f#1 derived | via=x | op=3[F | in=16[x] | guard=-\n",
        "6.18- f.c:f#1 derived | via=x | op=3 | in=16[x] | guard=-\n",
        "6.18- f.c:f#1 derived | via=x | op=[F] | in=16[x] | guard=-\n"}) {
    EXPECT_THAT(HeaderOf(row), IsRefused("no op=, no in= or no guard=")) << row;
  }
}

TEST(RowShapesTextTest, ARowThatNamesNoOpcodeIsNoShapeOfAnOp) {
  for (std::string_view opcode :
       {"0[never stored] | in=-", "any[fuse_open_out.open_flags] | in=any"}) {
    EXPECT_THAT(HeaderOf(absl::StrCat(Row(kGetattr, "16[a]"),
                                      "6.18- f.c:f#1 derived | via=x | opcode=",
                                      opcode, " | out=-\n")),
                IsOk());
  }
}

TEST(RowShapesTextTest, ANewKindOfRowNamingNoOpcodeIsAnError) {
  EXPECT_THAT(HeaderOf("6.18- f.c:f#1 derived | via=x | "
                       "opcode=any[fuse_other.field] | in=16[x]\n"),
              IsRefused("unknown kind"));
}

TEST(RowShapesTextTest, ASecondShapeIsAnErrorAndAnExtensionOneCountedApart) {
  EXPECT_THAT(HeaderOf(absl::StrCat(Row(kGetattr, "16[a]", "opaque", "6.18"),
                                    Row(kGetattr, "8[a]", "opaque", "7.4-"))),
              IsRefused("two shapes of FUSE_GETATTR may come"));
  EXPECT_THAT(
      HeaderOf(absl::StrCat(Row(kGetattr, "16[a]"),
                            Row(kGetattr, "16[a];ext[e]"),
                            Row(kGetattr, "16[a];ext[f]"))),
      absl_testing::IsOkAndHolds(HasSubstr("kFuseGetattrExtensionShapes = 1")));
  // No shape is given of what is sent with an extension alone.
  EXPECT_THAT(HeaderOf(Row(kGetattr, "16[a];ext[e]")),
              absl_testing::IsOkAndHolds(Not(HasSubstr("case 3"))));
}

TEST(RowShapesTextTest, EveryKindOfItemIsGiven) {
  std::string rows = absl::StrCat(
      "# a comment\n",
      Row(kSetxattr, "8[s];cstr[n];bytes[len == arg0.fuse_setxattr_in.size]"),
      Row("53[FUSE_COPY_FILE_RANGE_64]", "16[s];cstr[n]"));
  EXPECT_THAT(
      HeaderOf(rows),
      absl_testing::IsOkAndHolds(AllOf(
          HasSubstr("RowItemKind::kString"), HasSubstr("RowItemKind::kPayload"),
          HasSubstr("return kFuseCopyFileRange64Shape;"))));
}

// The shape that comes is the one whose guard holds after the daemon's answer.
TEST(RowShapesTextTest, TheAnswerToInitDecidesWhichShapeComes) {
  std::string write =
      absl::StrCat(Row(kWrite, "24[a]", "fuse_conn.minor < 9 && opaque"),
                   Row(kWrite, "40[a]", "!(fuse_conn.minor < 9) && opaque"));
  EXPECT_THAT(HeaderOf(write), absl_testing::IsOkAndHolds(AllOf(
                                   HasSubstr("40"), Not(HasSubstr("24")))));

  std::string setxattr = absl::StrCat(
      kSetxattrExt, Row(kSetxattr, "16[a]", "fuse_conn.setxattr_ext"),
      Row(kSetxattr, "8[a]", "!(fuse_conn.setxattr_ext)"));
  EXPECT_THAT(HeaderOf(setxattr),
              absl_testing::IsOkAndHolds(
                  AllOf(HasSubstr(".size = 8"), Not(HasSubstr("size = 16")))));
  // One that may grant the flag may be sent either.
  EXPECT_THAT(HeaderOf(setxattr, {.minor = 46, .granted = FUSE_SETXATTR_EXT}),
              IsRefused("two shapes of FUSE_SETXATTR"));
}

// Each of these leaves open whether the longer SETXATTR comes, so it may.
TEST(RowShapesTextTest, WhatTheRowsLeaveOpenMayCome) {
  std::string rows =
      absl::StrCat(Row(kSetxattr, "16[a]", "fuse_conn.setxattr_ext"),
                   Row(kSetxattr, "8[a]", "!(fuse_conn.setxattr_ext)"));
  for (std::string_view when :
       {"", "always", "if FUSE_OTHER", "if !FUSE_SETXATTR_EXT",
        "if (FUSE_SETXATTR_EXT && error) || (fuse_init_out.minor < 6)"}) {
    std::string init = when.empty() ? ""
                                    : absl::StrCat(
                                          "6.18- init sets f.c:f | "
                                          "fuse_conn.setxattr_ext=1 | ",
                                          when, "\n");
    EXPECT_THAT(HeaderOf(absl::StrCat(init, rows)), IsRefused("two shapes"))
        << when;
  }
  // One release that sets it otherwise is enough.
  EXPECT_THAT(
      HeaderOf(absl::StrCat(
          kSetxattrExt,
          "7.4- init sets f.c:g | fuse_conn.setxattr_ext=1 | always\n", rows)),
      IsRefused("two shapes"));
}

// The struct alone is the message with a payload of no bytes, if the guard says
// that the payload's count is 0.
TEST(RowShapesTextTest, AShapeWithNoBytesInItsPayloadIsNoSecondOne) {
  std::string whole =
      Row(kIoctl, "32[a];bytes[len == arg0.fuse_ioctl_in.in_size]");
  EXPECT_THAT(
      HeaderOf(absl::StrCat(
          Row(kIoctl, "32[a]", "!(arg0.fuse_ioctl_in.in_size)"), whole)),
      absl_testing::IsOkAndHolds(HasSubstr("RowItemKind::kPayload")));
  EXPECT_THAT(HeaderOf(absl::StrCat(Row(kIoctl, "32[a]"), whole)),
              IsRefused("two shapes of FUSE_IOCTL"));
  EXPECT_THAT(
      HeaderOf(absl::StrCat(
          Row(kIoctl, "32[a]", "!(arg0.fuse_ioctl_in.out_size)"), whole)),
      Not(IsOk()));
  // One that has a count that is not 0 is a shape of its own.
  EXPECT_THAT(
      HeaderOf(Row(kIoctl, "32[a];bytes[len == arg0.fuse_ioctl_in.in_size]",
                   "arg0.fuse_ioctl_in.in_size && opaque")),
      absl_testing::IsOkAndHolds(HasSubstr("RowItemKind::kPayload")));
  EXPECT_THAT(HeaderOf(absl::StrCat(
                  Row(kIoctl, "32[a]", "arg0.fuse_ioctl_in.in_size"), whole)),
              IsRefused("two shapes of FUSE_IOCTL"));
}

TEST(RowShapesTextTest, AGuardItCannotReadIsAnError) {
  for (std::string_view guard :
       {"fuse_conn.minor < x", "jiffies", "arg0.fuse_other.field",
        "!(arg0.fuse_other.field)", "fuse_conn.a == fuse_conn.b"}) {
    EXPECT_THAT(HeaderOf(Row(kIoctl, "32[a]", guard)),
                IsRefused("a guard this cannot read"))
        << guard;
  }
  EXPECT_THAT(HeaderOf(Row("17[FUSE_STATFS]", "-", "!(arg0.a.b)")),
              IsRefused("a guard this cannot read"));
}

// Each release must have been read for what the shapes rest on.
TEST(RowShapesTextTest, AReleaseThatLacksARowIsAnError) {
  std::string row = Row(kGetattr, "16[a]");
  std::string releases = "releases 6.18\nreleases 7.4\n";
  auto only_old = [](std::string_view rows) {
    return absl::StrReplaceAll(rows, {{"6.18- ", "6.18 "}});
  };
  EXPECT_THAT(HeaderOfText(
                  absl::StrCat(releases, kCompat, kMinor, kRing, only_old(row)),
                  kAnswers),
              IsRefused("7.4 lacks the rows of what it sends"));
  EXPECT_THAT(HeaderOfText(
                  absl::StrCat(releases, kCompat, only_old(kMinor), kRing, row),
                  kAnswers),
              IsRefused("7.4 lacks the rows of the minor"));
  EXPECT_THAT(HeaderOfText(
                  absl::StrCat(releases, only_old(kCompat), kMinor, kRing, row),
                  kAnswers),
              IsRefused("7.4 lacks the rows of what it rewrites"));
  EXPECT_THAT(HeaderOfText(
                  absl::StrCat(releases, kCompat, kMinor, only_old(kRing), row),
                  kAnswers),
              IsRefused("7.4 lacks the rows of where its ring"));
  EXPECT_THAT(HeaderOfText("", kAnswers), IsRefused("no kernel"));
}

TEST(RowShapesTextTest, AKernelThatMayRewriteARequestIsAnError) {
  std::string row = Row(kGetattr, "16[a]");
  EXPECT_THAT(HeaderOf(row, {.minor = 12, .granted = 0}), IsOk());
  EXPECT_THAT(HeaderOf(row, {.minor = 11, .granted = 0}),
              IsRefused("may rewrite what it sends at minor 11"));
  for (std::string_view compat : {"unconditional: why", "minor < x"}) {
    EXPECT_THAT(HeaderOf(absl::StrCat(row, "7.4- f.c:g compat ", compat, "\n")),
                IsRefused("may rewrite"))
        << compat;
  }
}

// Each way to put a request on a ring is given, in items of the shape: a first
// argument of no bytes is none.
TEST(RowShapesTextTest, WhatARingHasInOpInIsByEachKernel) {
  constexpr std::string_view kNone =
      "7.4- ring f.c:g | in_out=in.h | op_in=- | payload=in_args[0] and on\n";
  std::string rows = absl::StrCat(Row(kGetattr, "16[a]"),
                                  Row("1[FUSE_LOOKUP]", "0[zero];cstr[n]"),
                                  Row("17[FUSE_STATFS]", "-"));
  EXPECT_THAT(HeaderOf(rows), absl_testing::IsOkAndHolds(AllOf(
                                  HasSubstr("1> kFuseGetattrInOpIn = {{1}}"),
                                  HasSubstr("1> kFuseLookupInOpIn = {{0}}"),
                                  HasSubstr("1> kFuseStatfsInOpIn = {{0}}"))));
  EXPECT_THAT(HeaderOf(absl::StrCat(kNone, rows)),
              absl_testing::IsOkAndHolds(
                  AllOf(HasSubstr("2> kFuseGetattrInOpIn = {{0, 1}}"),
                        HasSubstr("1> kFuseLookupInOpIn = {{0}}"))));
  for (std::string_view other :
       {"in_out=in.h | op_in=in_args[1], where it has a size | "
        "payload=in_args[2] and on",
        "in_out=in.h | op_in=- | payload=in_args[1] and on",
        "in_out=- | op_in=- | payload=in_args[0] and on", "in_out=in.h"}) {
    EXPECT_THAT(HeaderOf(absl::StrCat(rows, "7.4- ring f.c:g | ", other, "\n")),
                IsRefused("a `ring` row this cannot read"))
        << other;
  }
}

TEST(RowShapesTextTest, AMinorThatIsNotTheAnswersIsAnError) {
  for (std::string_view set : {"fuse_chan.minor=7 | always",
                               "fuse_chan.minor=fuse_init_out.minor | if x"}) {
    EXPECT_THAT(HeaderOf(absl::StrCat(Row(kGetattr, "16[a]"),
                                      "7.4- init sets f.c:g | ", set, "\n")),
                IsRefused("a minor that is not the one of the answer"))
        << set;
  }
  EXPECT_THAT(HeaderOf("6.18- init sets f.c:g | fuse_conn.minor\n"),
              IsRefused("an `init sets` row this cannot read"));
}

}  // namespace
}  // namespace dcfs
