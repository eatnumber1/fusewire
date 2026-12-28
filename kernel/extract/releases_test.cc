// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// There is no proof of this. Tried: crux-llvm, as in //fusewire/proof, whose
// build has to replace the code that joins text
// (proofs/proof_only/kept_text_stubs.cc), and here the text is the result. In
// its place EverySetOfReleases tries each set there is of a few releases.
#include "kernel/extract/releases.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

constexpr Release k614 = {.version = 6, .minor = 14};
constexpr Release k6141 = {.version = 6, .minor = 14, .patch = 1};
constexpr Release k61410 = {.version = 6, .minor = 14, .patch = 10};
constexpr Release k615 = {.version = 6, .minor = 15};
constexpr Release k70 = {.version = 7};

TEST(ReleasesTest, AReleaseHasOneName) {
  for (const auto &[name, release] :
       std::vector<std::pair<std::string, Release>>{
           {"6.14", k614}, {"6.14.10", k61410}, {"7.0", k70}}) {
    EXPECT_THAT(ParseRelease(name), IsOkAndHolds(release));
    EXPECT_EQ(Name(release), name);
  }
  for (std::string_view other :
       {"", "6", "6.14.0", "6.14.1.1", "06.14", "6.x", "7.5-rc1", " 6.14"}) {
    EXPECT_THAT(ParseRelease(other),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(other)));
  }
}

// Releases are in the order of their numbers, whatever the order of the tables,
// and the rows in that of their own text.
TEST(ReleasesTest, AFileHasEachRowOnceAfterItsReleases) {
  std::vector<ReleaseTable> tables = {
      {.releases = {k70}, .rows = {"b new", "a all"}},
      {.releases = {k61410}, .rows = {"a all", "c twice", "c twice"}},
      {.releases = {k614, k6141}, .rows = {"a all", "c twice", "d old"}},
      {.releases = {k615}, .rows = {"a all", "d old"}}};
  EXPECT_THAT(MergeTables(tables), IsOkAndHolds("releases 6.14 6.14.1 6.14.10\n"
                                                "releases 6.15\n"
                                                "releases 7.0\n"
                                                "6.14- a all\n"
                                                "7.0- b new\n"
                                                "6.14-6.14.10 c twice\n"
                                                "6.14.10 c twice\n"
                                                "6.14-6.14.1,6.15 d old\n"));
  EXPECT_THAT(MergeTables({}), IsOkAndHolds(""));
}

TEST(ReleasesTest, TwoTablesOfOneReleaseAreRefused) {
  std::vector<ReleaseTable> tables = {{.releases = {k614}, .rows = {}},
                                      {.releases = {k615, k614}, .rows = {}}};
  EXPECT_THAT(MergeTables(tables),
              StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("6.14")));
}

// A row of each set of the releases, the empty one too: all of the tables come
// back from the file, and the file from the tables.
TEST(ReleasesTest, EverySetOfReleases) {
  std::vector<Release> releases = {k614, k6141, k61410, k615, k70};
  std::vector<ReleaseTable> tables;
  for (size_t at = 0; at < releases.size(); ++at) {
    ReleaseTable table = {.releases = {releases[at]}, .rows = {}};
    for (size_t set = 0; set < size_t{1} << releases.size(); ++set) {
      if ((set >> at & 1) != 0) {
        // Of one width, so that they are sorted.
        table.rows.push_back(
            absl::StrCat("row ", absl::Dec(set, absl::kZeroPad2)));
      }
    }
    tables.push_back(table);
  }
  absl::StatusOr<std::string> file = MergeTables(tables);
  ASSERT_THAT(file, absl_testing::IsOk());
  EXPECT_THAT(SplitTables(*file), IsOkAndHolds(tables));
}

TEST(ReleasesTest, ReleasesOfOneTableAreTogether) {
  std::string file =
      "# a comment\nreleases 6.14 6.14.1\nreleases 6.15\nreleases 7.0\n"
      "6.14- a\n6.14.1,7.0- b\n";
  EXPECT_THAT(SplitTables(file),
              IsOkAndHolds(ElementsAre(
                  ReleaseTable{.releases = {k614, k615}, .rows = {"a"}},
                  ReleaseTable{.releases = {k6141, k70}, .rows = {"a", "b"}})));
  EXPECT_THAT(RowsOfEachTable(file),
              IsOkAndHolds("6.14 a\n6.14.1 a\n6.14.1 b\n"));
  EXPECT_THAT(SplitTables("# none\n"), IsOkAndHolds(IsEmpty()));
}

TEST(ReleasesTest, AFileThatIsNotMergedIsRefused) {
  for (std::string_view bad :
       {// The releases.
        "releases 6.15 6.14\n", "releases 6.14 6.14\n", "releases 6.14  6.15\n",
        "releases x\n", "releases 6.14\n6.14- a\nreleases 6.15\n",
        // A row's.
        "6.14 a\n", "releases 6.14\n6.15 a\n", "releases 6.14\nx a\n",
        "releases 6.14 6.15 7.0\n6.15-6.14 a\n",
        "releases 6.14 6.15 7.0\n6.14,6.15 a\n",
        "releases 6.14 6.15 7.0\n7.0-,6.14 a\n",
        "releases 6.14 6.15 7.0\n6.14,6.14 a\n",
        "releases 6.14 6.15 7.0\n6.14-7.0 a\n",
        "releases 6.14 6.15 7.0\n6.14--6.15 a\n",
        "releases 6.14 6.15 7.0\n6.14, a\n"}) {
    EXPECT_THAT(SplitTables(bad), StatusIs(absl::StatusCode::kInvalidArgument))
        << bad;
    EXPECT_THAT(RowsOfEachTable(bad),
                StatusIs(absl::StatusCode::kInvalidArgument));
  }
}

}  // namespace
}  // namespace dcfs
