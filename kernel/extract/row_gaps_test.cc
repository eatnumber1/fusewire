// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// row_gaps.txt: its form, and that it speaks of each kind of row that table.txt
// has, of what is owed of every kind, and of no other.
//
// No proof: the texts of two files have no model to prove against. None tried.
#include "kernel/extract/row_gaps.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_split.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_arguments.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::HasSubstr;

std::string Read(std::string_view argument) {
  absl::StatusOr<std::string> text =
      ReadFileToString(RequiredArgument(argument));
  EXPECT_THAT(text, IsOk());
  return text.ok() ? *std::move(text) : "";
}

TEST(RowGapsTest, EachKindOfRowHasALineAndNoOther) {
  absl::StatusOr<std::string> rows = RowsOfEachTable(Read("TABLE"));
  ASSERT_THAT(rows, IsOk());
  absl::btree_set<std::string_view> in_table = {kEveryKind};
  for (std::string_view line : absl::StrSplit(*rows, '\n', absl::SkipEmpty())) {
    in_table.insert(KindOfRow(line.substr(line.find(' ') + 1)));
  }
  absl::StatusOr<std::vector<RowGap>> gaps = ReadRowGaps(Read("GAPS"));
  ASSERT_THAT(gaps, IsOk());
  absl::btree_set<std::string_view> in_gaps;
  for (const RowGap &gap : *gaps) {
    in_gaps.insert(gap.kind);
  }
  EXPECT_EQ(in_gaps, in_table);
  // A kind is the word before the number.
  EXPECT_EQ(KindOfRow("fs/fuse/dir.c:f#2 derived | via=x"), "derived");
  EXPECT_EQ(KindOfRow("fs/fuse/fuse_i.h:f reply#3 if `x`"), "reply");
  EXPECT_EQ(KindOfRow("fs/fuse/dev.c:f copy: not the daemon's"), "copy");
  EXPECT_EQ(KindOfRow("locks fs/fuse/dir.c:f | leaves l"), "locks");
  EXPECT_EQ(KindOfRow("op"), "op");
}

TEST(RowGapsTest, ALineIsAGapOrSaysThatThereIsNone) {
  EXPECT_THAT(
      ReadRowGaps("# text\nread | G7 | not read\nread | G10 | whole\n"
                  "value | - | no gap is known\n"),
      IsOkAndHolds(ElementsAre(
          RowGap{.kind = "read", .id = "G7", .words = "not read"},
          RowGap{.kind = "read", .id = "G10", .words = "whole"},
          RowGap{.kind = "value", .id = "", .words = "no gap is known"})));
  for (std::string_view bad :
       {"read | G7", "read | G | x", "read | 7 | x", "read | G7a | x"}) {
    EXPECT_THAT(ReadRowGaps(bad), StatusIs(absl::StatusCode::kInvalidArgument,
                                           HasSubstr("no `KIND | GAP")))
        << bad;
  }
  for (std::string_view bad :
       {"read | G7 | x\nread | - | y", "read | - | y\nread | G7 | x"}) {
    EXPECT_THAT(ReadRowGaps(bad), StatusIs(absl::StatusCode::kInvalidArgument,
                                           HasSubstr("has another line")))
        << bad;
  }
}

}  // namespace
}  // namespace dcfs
