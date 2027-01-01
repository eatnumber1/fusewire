// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// fact_gaps: a fact gets the rows of its kinds alone, and has to say of each of
// their gaps whether it rests on it.
// No proof: the texts of a file have no model to prove against. None tried.
#include "proofs/fact_gaps.h"

#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/releases.h"
#include "kernel/extract/row_gaps.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::UnorderedElementsAre;

TEST(FactGapsTest, AFactGetsTheRowsOfItsKindsAlone) {
  std::vector<ReleaseTable> tables = {
      {.releases = {},
       .rows = {"rule x", "fs/fuse/dev.c:f reply#3 if `x`",
                "fs/fuse/dev.c:f derived | x", "field a.b is 0"}}};
  EXPECT_THAT(TablesOfFact("rules", tables),
              IsOkAndHolds(ElementsAre(ReleaseTable{
                  .releases = {},
                  .rows = {"rule x", "fs/fuse/dev.c:f reply#3 if `x`"}})));
  EXPECT_THAT(TablesOfFact("x", tables),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(FactGapsTest, EachGapOfItsRowsIsOwedOrNot) {
  std::vector<RowGap> gaps = {
      {.kind = "*", .id = "G1", .words = "of each"},
      {.kind = "field", .id = "G2", .words = "one"},
      {.kind = "field", .id = "G2", .words = "another"},
      {.kind = "field", .id = "G3", .words = "x"},
      {.kind = "other", .id = "G4", .words = "x"},
  };
  // It may owe what its rows do not, and by another list than the gaps'.
  EXPECT_THAT(WrongInWhatIsSaid(
                  "zeros",
                  {.owed = {"G1", "G2", "G4", "R3"}, .not_owed = {"G3"}}, gaps),
              IsOkAndHolds(IsEmpty()));
  EXPECT_THAT(
      WrongInWhatIsSaid("zeros",
                        {.owed = {"G3", "G5"}, .not_owed = {"G3", "G2", "G4"}},
                        gaps),
      IsOkAndHolds(UnorderedElementsAre(
          HasSubstr("`* | G1 | of each` is neither"),
          HasSubstr("`field | G3 | x` is both"),
          HasSubstr("G4 is in `not_owed`"), HasSubstr("G5 is in `owed`"))));
  EXPECT_THAT(WrongInWhatIsSaid("zeros", {}, {}),
              IsOkAndHolds(ElementsAre(HasSubstr("rows `field`"),
                                       HasSubstr("rows `*`"))));
}

}  // namespace
}  // namespace dcfs
