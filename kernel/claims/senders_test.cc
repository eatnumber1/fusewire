// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the proofs about fuse_copy_out_args take for granted of a request
// (args_are_there in fuse_copy_out_args.c), for each place that sends one: a
// `derived` row of //kernel/extract:table.txt has its fuse_args when they
// become the request's. That nobody changes them until the answer is there is
// not checked.
//
// No proof, and none tried: this reads a file, which the extractor makes from
// the kernel's source.
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/match.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "fusewire/testonly/test_arguments.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

// What follows `name` in the field of `row` that begins with it.
std::string_view Field(std::string_view row, std::string_view name) {
  for (std::string_view field : absl::StrSplit(row, " | ")) {
    if (absl::ConsumePrefix(&field, name)) return field;
  }
  ADD_FAILURE() << "no " << name << " in " << row;
  return "";
}

TEST(SendersTest, EachGivesRoomForItsAnswerAndALastArgumentThatMayBeShort) {
  // source: the length of out_args in struct fuse_args.
  constexpr size_t kRoom = 2;
  ASSERT_OK_AND_ASSIGN(std::string table,
                       ReadFileToString(RequiredArgument("TABLE")));
  std::vector<std::string_view> unknown;
  size_t known = 0;
  for (std::string_view row : absl::StrSplit(table, '\n')) {
    if (row.starts_with('#') || !absl::StrContains(row, " derived | ")) {
      continue;
    }
    std::string_view out = Field(row, "out=");
    if (out == "any") {
      std::vector<std::string_view> words = absl::StrSplit(row, ' ');
      unknown.push_back(words[1]);
      continue;
    }
    std::vector<std::string_view> arguments =
        absl::StrSplit(absl::StripSuffix(out, "-"), ';', absl::SkipEmpty());
    EXPECT_LE(arguments.size(), kRoom) << row;
    bool may_be_short =
        !absl::StrContains(Field(row, "flags="), "out_argvar:0");
    EXPECT_TRUE(!may_be_short || !arguments.empty()) << row;
    ++known;
  }
  EXPECT_GT(known, 0);
  // Its arguments come from the fuse_file, where fuse_prepare_release left
  // them: no argument of an answer, which fuse_file_put.c claims.
  EXPECT_THAT(unknown, testing::ElementsAre("fs/fuse/file.c:fuse_file_put#1",
                                            "fs/fuse/file.c:fuse_file_put#2"));
}

}  // namespace
}  // namespace dcfs
