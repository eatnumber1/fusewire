// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// dirent_names_text: a row it cannot read is an error, not a smaller header.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// splits strings into sets on the heap for one given text only, which these
// tests do natively. None tried. That the header is right is the proof's to
// find (harness_name.cc).
#include "proofs/dirent_names_text.h"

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
using ::testing::AllOf;
using ::testing::HasSubstr;

absl::StatusOr<std::string> HeaderOfText(std::string_view file) {
  ASSIGN_OR_RETURN(std::vector<ReleaseTable> tables, SplitTables(file));
  return DirentNamesHeader(tables);
}

constexpr std::string_view kEmpty =
    "`!dirent->namelen` where `nbytes >= 24` | then returns -EIO | else "
    "returns -EIO or 0";
constexpr std::string_view kSlash =
    "`memchr(dirent->name, '/', dirent->namelen) != NULL`, which is "
    "`memchr(dirent->name, '/', dirent->namelen) != ((void *)0)` where not "
    "`reclen > nbytes` | then returns -EIO, and an inode may be bad | else "
    "returns 0";

std::string Row(std::string_view parser, std::string_view rest,
                std::string_view releases = "6.18-") {
  return absl::StrCat(releases, " fs/fuse/readdir.c:", parser, " reply#1 if ",
                      rest, " | for=FUSE_READDIR\n");
}

// The header for two releases that refuse an empty name, and have `rows`.
absl::StatusOr<std::string> HeaderOf(std::string_view rows) {
  return HeaderOfText(absl::StrCat("releases 6.18\nreleases 7.4\n",
                                   Row("parse_dirfile", kEmpty),
                                   Row("parse_dirplusfile", kEmpty), rows));
}

auto IsRefused(std::string_view why) {
  return StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(why));
}

TEST(DirentNamesTextTest, EachWayToRefuseANameIsInTheHeaderOnce) {
  EXPECT_THAT(
      HeaderOf(Row("parse_dirplusfile",
                   "`reclen > nbytes` | then returns 0 | else returns 0")),
      IsOkAndHolds(AllOf(HasSubstr("bool, 1> IsNameRefusedByAnyKernel("),
                         HasSubstr("      (!dirent.namelen),\n"))));
  // One parser of one release that asks more is another way.
  EXPECT_THAT(HeaderOf(Row("parse_dirfile", kSlash, "7.4-")),
              IsOkAndHolds(AllOf(
                  HasSubstr("bool, 2> IsNameRefusedByAnyKernel("),
                  HasSubstr("      (!dirent.namelen),\n"
                            "      (!dirent.namelen) || "
                            "(absl::StrContains(dirent.name, '/')),\n"))));
  EXPECT_THAT(HeaderOf(Row("parse_dirfile",
                           "`dirent->namelen` | then returns 0 | else returns "
                           "-EIO")),
              IsOkAndHolds(HasSubstr("!(dirent.namelen)")));
}

TEST(DirentNamesTextTest, AnErrorThatIsNotOfTheNameIsAnError) {
  EXPECT_THAT(HeaderOf(Row("parse_dirfile",
                           "`dirent->type > 15` | then returns -EIO | else "
                           "returns 0")),
              IsRefused("was not written for, by `dirent->type`"));
  EXPECT_THAT(HeaderOf(Row("parse_dirfile",
                           "`!dirent->namelen` where `fc->strict` | then "
                           "returns -EIO | else returns 0")),
              IsRefused("was not written for, by `fc->strict`"));
  EXPECT_THAT(HeaderOf(Row("parse_dirfile",
                           "`fuse_emit()` | then returns -ENOMEM or 0 | else "
                           "returns 0")),
              IsRefused("no row says when it returns that"));
}

TEST(DirentNamesTextTest, AReleaseThatRefusesNoNameIsAnError) {
  EXPECT_THAT(HeaderOfText(absl::StrCat(
                  "releases 6.18\nreleases 7.4\n", Row("parse_dirfile", kEmpty),
                  Row("parse_dirplusfile", kEmpty, "6.18"))),
              IsRefused("7.4 refuses no name in fs/fuse/readdir.c:parse_dirp"));
  EXPECT_THAT(HeaderOfText(""), IsRefused("no kernel"));
}

}  // namespace
}  // namespace dcfs
