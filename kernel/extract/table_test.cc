// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/table.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_join.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::Eq;
using ::testing::Field;
using ::testing::HasSubstr;
using ::testing::Optional;

// No proof: a file's text has no model to prove against. None tried.
TEST(ArchitecturesFileTest, HasWhatIsNotAsOnX8664) {
  std::vector<ArchitectureRows> architectures = {
      {.name = "6.14 arm64", .rows = "6.14 a\n", .x86_64 = "6.14 a\n"},
      {.name = "6.14 mips",
       .rows = "6.14 a\n6.14 c\n",
       .x86_64 = "6.14 b\n6.14 a\n"}};
  EXPECT_EQ(ArchitecturesFile("# header\n6.13 mips\n- 6.13 a\n", architectures),
            "# header\n6.14 arm64\n6.14 mips\n- 6.14 b\n+ 6.14 c\n");
}

TEST(TableTest, TheSameTablesHaveNoDiff) {
  EXPECT_EQ(DiffTable("a\nb\n", "b\na\n"), "");
}

TEST(TableTest, TheDiffNamesALineEachSideLacks) {
  EXPECT_EQ(DiffTable("a\nb\nc\n", "a\nc\nd\n"), "- b\n+ d\n");
}

TEST(TableTest, ALineAtEitherEndOfEitherTableIsOneSidesAlone) {
  EXPECT_EQ(DiffTable("a\nb\n", "a\n"), "- b\n");
  EXPECT_EQ(DiffTable("b\n", "a\nb\n"), "+ a\n");
}

TEST(TableTest, ALineThatChangedIsOneRemovedAndOneAdded) {
  EXPECT_EQ(DiffTable("6.12 FUSE_X out=1\n", "6.12 FUSE_X out=2\n"),
            "- 6.12 FUSE_X out=1\n+ 6.12 FUSE_X out=2\n");
}

TEST(TableTest, AConditionAndATableRowAreToldApartByTheirText) {
  EXPECT_EQ(KindOf("7.3.9 a.c:f#1 derived | via=x | op=1[FUSE_X]"),
            RowKind::kTable);
  EXPECT_EQ(KindOf("7.3.9 a.c:g consumer copies nothing"), RowKind::kTable);
  EXPECT_EQ(KindOf("7.3.9 a.c:g asks `o->n`"), RowKind::kCondition);
  EXPECT_EQ(KindOf("7.3.9 a.c:h compat minor < 4;9;12"), RowKind::kTable);
}

TEST(TableTest, AFileIsTheHeaderOfTheOldOneAndTheSortedRowsOfItsKind) {
  std::vector<std::string> rows = {
      "7.3.9 b.c:g asks `x`\n7.3.9 a.c:f#1 derived | y\n",
      "6.12.122 a.c:f#1 derived | y\n6.12.122 c.c:h asks `z`\n"};
  EXPECT_THAT(BuildFile("# the table\n# grammar\n6.12.122 old row\n", rows,
                        RowKind::kTable),
              IsOkAndHolds("# the table\n# grammar\nreleases 6.12.122\n"
                           "releases 7.3.9\n6.12.122- a.c:f#1 derived | y\n"));
  EXPECT_THAT(BuildFile("# conditions\n", rows, RowKind::kCondition),
              IsOkAndHolds("# conditions\nreleases 6.12.122\n"
                           "releases 7.3.9\n7.3.9- b.c:g asks `x`\n"
                           "6.12.122 c.c:h asks `z`\n"));
}

TEST(TableTest, TheRowsOfAKernelAreAllOfOneRelease) {
  for (const std::string &text : {"", "7.3.9 a\n6.12.122 a\n", "7.x a\n"}) {
    EXPECT_THAT(BuildFile("", std::vector<std::string>{text}, RowKind::kTable),
                StatusIs(absl::StatusCode::kInvalidArgument))
        << text;
  }
}

TEST(TableTest, ATableThatDerivesAllIsRight) {
  EXPECT_THAT(
      AllDerived(
          "7.3.9",
          std::vector<std::string>{
              "7.3.9 a.c:f#1 derived | via=x | op=3[FUSE_GETATTR] | in=-",
              "7.3.9 a.c:p#1 derived | opcode=0[never stored] | unsent=p",
              "7.3.9 a.c:m consumer copies nothing",
              // The source of the kernel says anything it likes.
              "7.3.9 a.c:n reply#1 if `x /* not derived */` | then goes on",
              "7.3.9 a.c:n asks `x /* not modelled */`"}),
      IsOk());
}

// Each kind of row that says that the table lacks something, and the error has
// every one of them.
TEST(TableTest, ARowThatIsNotDerivedMakesNoTable) {
  std::vector<std::string> lacking = {
      "7.3.9 a.c:g#1 not derived: in_numargs: why | op=22[FUSE_GETXATTR]",
      "7.3.9 a.c:k not derived: the object `args` escapes: why",
      "7.3.9 a.c:n compat not derived: minor is used",
      "7.3.9 a.c:h header not derived: why",
      "7.3.9 a.c:e not modelled: hand-built request | op=2[FUSE_FORGET]",
      "7.3.9 a.c:r copy#1 out: to the ring, not modelled: why",
      "7.3.9 a.c:m consumer not modelled",
      "7.3.9 a.c:q a row that quotes `x` | not derived: why",
      "7.3.9 a.c:o#1 derived | via=x | opcode=0[never stored] | in=- | out=-"};
  for (const std::string &row : lacking) {
    EXPECT_THAT(AllDerived("7.3.9", std::vector<std::string>{row}),
                StatusIs(absl::StatusCode::kFailedPrecondition,
                         AllOf(HasSubstr("7.3.9: "), HasSubstr(row))))
        << row;
  }
  EXPECT_THAT(AllDerived("7.3.9", lacking),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr(absl::StrJoin(lacking, "\n"))));
}

// An OpField of this value and text.
auto IsField(int64_t value, std::string_view text) {
  return AllOf(Field(&OpField::value, value), Field(&OpField::text, text));
}

TEST(TableTest, AnOpFieldIsTheFirstOneOutsideQuotedSource) {
  EXPECT_THAT(OpFieldOf("7.3.9 a.c:f consumer not modelled"),
              IsOkAndHolds(Eq(std::nullopt)));
  EXPECT_THAT(
      OpFieldOf("7.3.9 a.c:g#1 not derived: why | op=22[FUSE_GETXATTR]"),
      IsOkAndHolds(Optional(IsField(22, "22[FUSE_GETXATTR]"))));
  // A field in the middle of a row ends at the next one.
  EXPECT_THAT(
      OpFieldOf("7.3.9 a.c:g#1 not derived: site not wholly derived | via=x "
                "| op=22[FUSE_GETXATTR] | in=- | out=8"),
      IsOkAndHolds(Optional(IsField(22, "22[FUSE_GETXATTR]"))));
  // A reason quotes C source before its real field.
  EXPECT_THAT(
      OpFieldOf(
          "7.3.9 a.c:g#1 not derived: `x = a | op=3` is used | op=7[FUSE_X]"),
      IsOkAndHolds(Optional(IsField(7, "7[FUSE_X]"))));
  EXPECT_THAT(OpFieldOf("7.3.9 a.c:g#1 not derived: `a | op=3` only"),
              IsOkAndHolds(Eq(std::nullopt)));
}

// A backtick left open makes every ` | op=` after it look quoted: the field
// would be lost, so the row is an error.
TEST(TableTest, ARowWithAnOpenBacktickAndAnOpFieldFailsNamingTheRow) {
  std::string row = "7.3.9 a.c:g#1 not derived: `x is | op=7[FUSE_X]";
  EXPECT_THAT(OpFieldOf(row),
              StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(row)));
  EXPECT_THAT(OpFieldOf("7.3.9 a.c:g#1 not derived: `x is open"),
              IsOkAndHolds(Eq(std::nullopt)));
}

TEST(TableTest, AnOpFieldThatIsNotANumberFailsNamingTheRow) {
  std::string row = "7.3.9 a.c:g#1 not derived: why | op=FUSE_X";
  EXPECT_THAT(OpFieldOf(row),
              StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(row)));
}

TEST(TableTest, TheMismatchSaysHowToRegenerate) {
  std::string text = TableMismatch("a\n", "b\n", "make table");
  EXPECT_THAT(text, HasSubstr("- a\n+ b\n"));
  EXPECT_THAT(text, HasSubstr("fix: regenerate with make table\n"));
}

}  // namespace
}  // namespace dcfs
