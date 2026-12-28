// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The opcode rows on a small enum and on rows copied from the kernels' own:
// what each status says, and that an opcode the enum gains is one new row.
#include "kernel/extract/opcodes.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/table.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;

// include/uapi/linux/fuse.h in miniature: the enum a unit includes.
constexpr char kEnum[] = R"(
enum fuse_opcode {
  FUSE_LOOKUP = 1, FUSE_FORGET = 2, FUSE_GETATTR = 3, FUSE_SETATTR = 4,
  FUSE_GETXATTR = 22, FUSE_RMDIR = 11, CUSE_INIT = 4096,
  FUSE_INIT_BSWAP_RESERVED = 436207616,
};
)";

// What DeclaredOpcodes gives for one unit per source.
absl::StatusOr<std::vector<Opcode>> Declared(
    const std::vector<std::string> &sources) {
  std::vector<std::unique_ptr<clang::ASTUnit>> units;
  std::vector<clang::ASTContext *> contexts;
  for (const std::string &code : sources) {
    absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit = ParseUnit(
        code, {"-std=gnu11"}, absl::StrCat("fs/fuse/f", units.size(), ".c"));
    if (!unit.ok()) {
      return unit.status();
    }
    contexts.push_back(&(*unit)->getASTContext());
    units.push_back(*std::move(unit));
  }
  return DeclaredOpcodes("k", contexts);
}

// A row of each kind, as the kernels' own are.
constexpr char kDerivedGetattr[] =
    "k fs/fuse/dir.c:fuse_do_getattr#1 derived | via=fuse_simple_request | "
    "op=3[FUSE_GETATTR] | in=16[sizeof(inarg)] | out=104[sizeof(outarg)] | "
    "compat=adjusted | guard=opaque";
constexpr char kDerivedForget[] =
    "k fs/fuse/dev.c:send_forget#1 derived | via=fuse_simple_request | "
    "op=2[FUSE_FORGET] | in=8[sizeof(inarg)] | out=- | compat=none | "
    "guard=opaque";
// The row of the op with `value`, whose text after the name is `rest`.
std::string At(int64_t value, std::string_view rest) {
  return absl::StrCat("k op ", absl::StrFormat("%10d", value), " ", rest);
}

std::vector<Opcode> Enum() {
  absl::StatusOr<std::vector<Opcode>> declared = Declared({kEnum});
  EXPECT_THAT(declared, IsOk());
  return declared.ok() ? *declared : std::vector<Opcode>();
}

absl::StatusOr<std::vector<std::string>> Ops(
    const std::vector<std::string> &rows) {
  return OpRows("k", Enum(), rows);
}

TEST(OpcodesTest, TheEnumGivesEveryEnumeratorByValue) {
  absl::StatusOr<std::vector<Opcode>> declared = Declared({kEnum});
  ASSERT_THAT(declared, IsOk());
  std::vector<std::string> shown;
  for (const Opcode &op : *declared) {
    shown.push_back(absl::StrCat(op.value, " ", op.name));
  }
  EXPECT_THAT(
      shown,
      ElementsAre("1 FUSE_LOOKUP", "2 FUSE_FORGET", "3 FUSE_GETATTR",
                  "4 FUSE_SETATTR", "11 FUSE_RMDIR", "22 FUSE_GETXATTR",
                  "4096 CUSE_INIT", "436207616 FUSE_INIT_BSWAP_RESERVED"));
}

TEST(OpcodesTest, EachOpHasTheCountOfTheRowsThatNameIt) {
  absl::StatusOr<std::vector<std::string>> rows =
      Ops({kDerivedGetattr, kDerivedForget, kDerivedForget,
           "k fs/fuse/dev.c:f consumer copies nothing"});
  ASSERT_THAT(rows, IsOk());
  EXPECT_THAT(
      *rows,
      ElementsAre(
          At(1, "FUSE_LOOKUP | derived=0"), At(2, "FUSE_FORGET | derived=2"),
          At(3, "FUSE_GETATTR | derived=1"), At(4, "FUSE_SETATTR | derived=0"),
          At(11, "FUSE_RMDIR | derived=0"), At(22, "FUSE_GETXATTR | derived=0"),
          At(4096, "CUSE_INIT | derived=0"),
          At(436207616, "FUSE_INIT_BSWAP_RESERVED | derived=0")));
  // The table's file is sorted bytewise: the rows are already in the order
  // of the values.
  EXPECT_TRUE(std::ranges::is_sorted(*rows));
  // No op row may read as a derived row to the checks that tell them apart by
  // their text.
  for (const std::string &row : *rows) {
    EXPECT_FALSE(absl::StrContains(row, " derived | ")) << row;
    EXPECT_EQ(KindOf(row), RowKind::kTable) << row;
  }
}

// The case that is the point of the rows: the kernel's enum gains an opcode
// that no row names, and the table gains exactly one line, for it.
TEST(OpcodesTest, ANewEnumeratorIsOneNewLineAndNothingElseMoves) {
  std::vector<std::string> rows = {kDerivedGetattr, kDerivedForget};
  absl::StatusOr<std::vector<std::string>> before = Ops(rows);
  ASSERT_THAT(before, IsOk());
  absl::StatusOr<std::vector<Opcode>> grown =
      Declared({R"(enum fuse_opcode { FUSE_LOOKUP = 1, FUSE_FORGET = 2,
           FUSE_GETATTR = 3, FUSE_SETATTR = 4, FUSE_GETXATTR = 22,
           FUSE_RMDIR = 11, CUSE_INIT = 4096, FUSE_FUTURE = 60,
           FUSE_INIT_BSWAP_RESERVED = 436207616 };)"});
  ASSERT_THAT(grown, IsOk());
  absl::StatusOr<std::vector<std::string>> after = OpRows("k", *grown, rows);
  ASSERT_THAT(after, IsOk());
  std::string diff =
      DiffTable(absl::StrJoin(*before, "\n"), absl::StrJoin(*after, "\n"));
  EXPECT_EQ(diff, absl::StrCat("+ ", At(60, "FUSE_FUTURE | derived=0"), "\n"));
}

// A row that says `op=` and no number is a row this tool does not understand:
// it fails generation rather than count for no op.
TEST(OpcodesTest, AnOpFieldThatIsNotANumberFailsNamingTheRow) {
  std::string row = "k fs/fuse/a.c:f#1 derived | via=x | op=FUSE_X";
  EXPECT_THAT(Ops({row}),
              StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(row)));
}

// A row may quote C source before its real field.
TEST(OpcodesTest, TheRealOpFieldIsTheOneOutsideQuotedSource) {
  absl::StatusOr<std::vector<std::string>> rows =
      Ops({"k fs/fuse/a.c:f#1 derived | via=x | guard=`x = a | op=3` | "
           "op=22[FUSE_GETXATTR]"});
  ASSERT_THAT(rows, IsOk());
  EXPECT_THAT(*rows,
              testing::IsSupersetOf({At(22, "FUSE_GETXATTR | derived=1"),
                                     At(3, "FUSE_GETATTR | derived=0")}));
}

TEST(OpcodesTest, ARowNamingAnUndeclaredValueFailsNamingTheRow) {
  std::string row =
      "k fs/fuse/new.c:fuse_new#1 derived | via=fuse_simple_request | "
      "op=61[FUSE_NEW] | in=- | out=-";
  EXPECT_THAT(Ops({kDerivedGetattr, row}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       AllOf(HasSubstr(row), HasSubstr("k"),
                             HasSubstr("not declared"))));
}

TEST(OpcodesTest, AMissingEmptyOrDisagreedEnumFailsNamingTheKernel) {
  EXPECT_THAT(Declared({"int x;"}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       AllOf(HasSubstr("k:"), HasSubstr("fuse_opcode"))));
  EXPECT_THAT(Declared({"enum fuse_opcode { FUSE_X };", "int y;"}), IsOk());
  // C has no empty enum (Clang rejects it), so an enum with no enumerator
  // is one with no definition.
  EXPECT_THAT(Declared({"enum fuse_opcode;"}),
              StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("k:")));
  EXPECT_THAT(Declared({"enum fuse_opcode { FUSE_A = 1 };",
                        "enum fuse_opcode { FUSE_A = 2 };"}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       AllOf(HasSubstr("k:"), HasSubstr("disagree"))));
  EXPECT_THAT(Declared({"enum fuse_opcode { FUSE_A = 1 };",
                        "enum fuse_opcode { FUSE_B = 1 };"}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       AllOf(HasSubstr("k:"), HasSubstr("disagree"))));
  EXPECT_THAT(Declared({"enum fuse_opcode { FUSE_A = 1 };",
                        "enum fuse_opcode { FUSE_A = 1 };"}),
              IsOk());
  EXPECT_THAT(Declared({"enum fuse_opcode { FUSE_A = -1 };"}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       AllOf(HasSubstr("k:"), HasSubstr("FUSE_A"))));
  // The largest value a row can show is 9999999999.
  EXPECT_THAT(Declared({"enum fuse_opcode { FUSE_A = 9999999999 };"}), IsOk());
  EXPECT_THAT(Declared({"enum fuse_opcode { FUSE_A = 10000000000 };"}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       AllOf(HasSubstr("k:"), HasSubstr("FUSE_A"))));
}

// Another enum in the unit is not the opcodes, whatever it holds.
TEST(OpcodesTest, AnotherEnumOfTheUnitIsIgnored) {
  absl::StatusOr<std::vector<Opcode>> declared =
      Declared({"enum other { X = 1 }; enum fuse_opcode { FUSE_A = 2 };"
                " enum later { Y = 3 };"});
  ASSERT_THAT(declared, IsOk());
  ASSERT_EQ(declared->size(), 1);
  EXPECT_EQ(declared->front().name, "FUSE_A");
  EXPECT_THAT(Declared({"enum other { X = 1 };"}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("fuse_opcode")));
}

// Two enumerators of one value are both kept, each saying so; a row naming
// the value counts for both.
TEST(OpcodesTest, TwoEnumeratorsOfOneValueAreBothKeptAndSayTheyShareIt) {
  absl::StatusOr<std::vector<Opcode>> declared =
      Declared({"enum fuse_opcode { FUSE_B = 5, FUSE_A = 5, FUSE_C = 6 };"});
  ASSERT_THAT(declared, IsOk());
  absl::StatusOr<std::vector<std::string>> rows =
      OpRows("k", *declared,
             std::vector<std::string>{
                 "k fs/fuse/a.c:f#1 derived | via=x | op=5[FUSE_A]"});
  ASSERT_THAT(rows, IsOk());
  EXPECT_THAT(*rows,
              ElementsAre(At(5, "FUSE_A | derived=1 | same value as FUSE_B"),
                          At(5, "FUSE_B | derived=1 | same value as FUSE_A"),
                          At(6, "FUSE_C | derived=0")));
  // observed_check_test takes a line with ` derived | ` for a derived row.
  for (const std::string &row : *rows) {
    EXPECT_FALSE(absl::StrContains(row, " derived | ")) << row;
  }
}

}  // namespace
}  // namespace dcfs
