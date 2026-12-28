// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The table the kernels' own fs/fuse source gives, byte for byte against the
// checked-in files. The rows of the kernels are the action outputs of
// //kernel/extract:rows_*; the product build never depends on them.
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_split.h"
#include "bedrock/testonly/case_name.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_environment.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/table.h"

namespace dcfs {
namespace {

constexpr char kRegenerate[] = "`bazel run //kernel/rows:table_regen`";

std::vector<std::string> ReadAll(std::string_view variable) {
  std::vector<std::string> texts;
  for (std::string_view path :
       absl::StrSplit(RequiredVariable(variable), ' ', absl::SkipEmpty())) {
    absl::StatusOr<std::string> text = ReadFileToString(path);
    EXPECT_THAT(text, absl_testing::IsOk());
    texts.push_back(text.ok() ? *std::move(text) : "");
  }
  return texts;
}

void CheckFile(std::string_view variable, RowKind kind) {
  absl::StatusOr<std::string> expected =
      ReadFileToString(RequiredVariable(variable));
  ASSERT_THAT(expected, absl_testing::IsOk());
  absl::StatusOr<std::string> actual =
      BuildFile(*expected, ReadAll("ROWS"), kind);
  ASSERT_THAT(actual, absl_testing::IsOk());
  EXPECT_TRUE(*actual == *expected)
      << TableMismatch(*expected, *actual, kRegenerate);
}

struct CheckedInFile {
  std::string_view name;
  std::string_view file;
  RowKind kind;
};

class FuseTableFileTest : public testing::TestWithParam<CheckedInFile> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(FuseTableFileTest, IsWhatTheKernelsGive) {
  CheckFile(GetParam().file, GetParam().kind);
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Cases, FuseTableFileTest,
    testing::Values(CheckedInFile{"TheCheckedInTableIsWhatTheKernelsGive",
                                  "TABLE", RowKind::kTable},
                    CheckedInFile{"TheCheckedInConditionsAreWhatTheKernelsGive",
                                  "CONDITIONS", RowKind::kCondition}),
    bedrock::CaseName());

// What another architecture has its own of, in the oldest release and the
// newest, is what the file says, and no more.
// No proof: it is asked of the kernels' own source. None tried.
TEST(FuseTableTest, WhatEachArchitectureHasOfItsOwnIsWhatTheKernelsGive) {
  std::vector<std::string> names =
      absl::StrSplit(RequiredVariable("ARCHITECTURES"), ',');
  std::vector<std::string> rows = ReadAll("ARCHITECTURE_ROWS");
  std::vector<std::string> x86_64 = ReadAll("X86_64_ROWS");
  ASSERT_EQ(rows.size(), names.size());
  ASSERT_EQ(x86_64.size(), names.size());
  std::vector<ArchitectureRows> architectures;
  architectures.reserve(names.size());
  for (size_t i = 0; i < names.size(); ++i) {
    architectures.push_back(
        {.name = names[i], .rows = rows[i], .x86_64 = x86_64[i]});
  }
  absl::StatusOr<std::string> expected =
      ReadFileToString(RequiredVariable("DIFFERENCES"));
  ASSERT_THAT(expected, absl_testing::IsOk());
  std::string actual = ArchitecturesFile(*expected, architectures);
  EXPECT_TRUE(actual == *expected)
      << TableMismatch(*expected, actual, kRegenerate);
}

// The table's claim that an engine invariant a kernel breaks fails the build
// holds only if LLVM's asserts were on in the run that made each kernel's
// rows: the tool says so in the stats it writes (extract_main.cc).
TEST(FuseTableTest, EveryKernelsRowsWereMadeWithLlvmAssertionsOn) {
  std::vector<std::string> stats = ReadAll("STATS");
  EXPECT_EQ(stats.size(), ReadAll("ROWS").size());
  EXPECT_THAT(stats, testing::Not(testing::IsEmpty()));
  for (const std::string &text : stats) {
    EXPECT_TRUE(absl::StartsWith(text, "assertions: on\n"))
        << "the rows were not made by a tool with LLVM's asserts on. The tool "
           "of the rows genrules is //kernel/extract:fuse_extract_asserted "
           "(asserting.bzl), which builds the analysis in fastbuild, without "
           "-DNDEBUG, in the exec configuration in every build mode; a "
           "genrule that runs the tool built another way, or a stats file made "
           "by hand, does not count.";
  }
}

}  // namespace
}  // namespace dcfs
