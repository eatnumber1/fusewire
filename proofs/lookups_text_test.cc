// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// lookups_text: what one kernel does is in the module, and a row it cannot read
// is an error.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// splits strings into sets on the heap for one given text only, which these
// tests do natively. None tried.
#include "proofs/lookups_text.h"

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

constexpr std::string_view kLookup =
    "lookup fs/fuse/dir.c:fuse_lookup_name | one; none if "
    "`fuse_invalid_attr(&outarg->attr)`; none if not `outarg->nodeid` | "
    "forgets=queue | for=FUSE_LOOKUP";
constexpr std::string_view kEvict =
    "forget fs/fuse/inode.c:fuse_evict_inode | `fi->nodeid` | `fi->nlookup` | "
    "after asking `fi->nlookup`";

std::string Row(std::string_view rest, std::string_view releases = "6.18-") {
  return absl::StrCat(releases, " ", rest, "\n");
}

// The module for two releases that have `rows`.
absl::StatusOr<std::string> ModuleOf(std::string_view rows) {
  ASSIGN_OR_RETURN(
      std::vector<ReleaseTable> tables,
      SplitTables(absl::StrCat("releases 6.18\nreleases 7.4\n", rows)));
  return KernelLookupsModule(tables);
}

// For two releases that have these rows too.
absl::StatusOr<std::string> ModuleWith(std::string_view rows) {
  return ModuleOf(absl::StrCat(Row(kLookup), Row(kEvict), rows));
}

auto IsRefused(std::string_view why) {
  return StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(why));
}

TEST(LookupsTextTest, WhatAKernelDoesWithAnEntryIsInTheModule) {
  EXPECT_THAT(ModuleWith(""),
              IsOkAndHolds(AllOf(
                  HasSubstr("DropsInvalidAnyKernel == {\n  \"FUSE_LOOKUP\"}"),
                  HasSubstr("TakesInvalidAnyKernel == {}"),
                  HasSubstr("ForgetsByQueueAnyKernel == {\n  \"FUSE_LOOKUP\"}"),
                  HasSubstr("ForgetsByRequestAnyKernel == {}"),
                  HasSubstr("EvictForgetsAllEveryKernel == TRUE"))));
}

TEST(LookupsTextTest, WhatOneFunctionOfOneKernelDoesIsInTheModule) {
  EXPECT_THAT(
      ModuleWith(absl::StrCat(
          Row("lookup fs/fuse/dir.c:fuse_dentry_revalidate | one; none if not "
              "`outarg.nodeid` | forgets=- | for=FUSE_LOOKUP",
              "7.4-"),
          Row("lookup fs/fuse/readdir.c:a | one; none, nor of those after it, "
              "if `reclen > nbytes` | forgets=request | for=FUSE_FORGET, "
              "FUSE_READDIRPLUS",
              "6.18"),
          Row("lookup fs/fuse/inode.c:b | one of `FUSE_ROOT_ID`, which is `1`, "
              "which no reply has"))),
      IsOkAndHolds(AllOf(
          HasSubstr("DropsInvalidAnyKernel == {\n  \"FUSE_LOOKUP\"}"),
          HasSubstr("TakesInvalidAnyKernel == {\n  \"FUSE_FORGET\",\n  "
                    "\"FUSE_LOOKUP\",\n  \"FUSE_READDIRPLUS\"}"),
          HasSubstr("ForgetsByQueueAnyKernel == {\n  \"FUSE_LOOKUP\"}"),
          HasSubstr("ForgetsByRequestAnyKernel == {\n  \"FUSE_FORGET\",\n  "
                    "\"FUSE_READDIRPLUS\"}"))));
}

TEST(LookupsTextTest, AnotherTypeThanAskedIsARefusalOfTheAttributes) {
  EXPECT_THAT(
      ModuleWith(Row("lookup fs/fuse/dir.c:a | one; none if `(outarg.attr.mode "
                     "^ mode) & S_IFMT`, which is `(outarg.attr.mode ^ mode) & "
                     "61440` | forgets=queue | for=FUSE_MKDIR")),
      IsOkAndHolds(HasSubstr("DropsInvalidAnyKernel == {\n  \"FUSE_LOOKUP\",\n "
                             " \"FUSE_MKDIR\"}")));
  // One of that type and a size that is too large it takes.
  EXPECT_THAT(
      ModuleWith(Row("lookup fs/fuse/dir.c:a | one; none if `(outarg.attr.mode "
                     "^ mode) & S_IFMT`, which is `(outarg.attr.mode ^ mode) & "
                     "61440` | forgets=queue | for=FUSE_MKDIR")),
      IsOkAndHolds(HasSubstr("TakesInvalidAnyKernel == {\n  \"FUSE_MKDIR\"}")));
}

TEST(LookupsTextTest, OneKernelThatForgetsOtherwiseIsNotEveryKernel) {
  constexpr std::string_view kOfAnInode =
      "forget fs/fuse/inode.c:fuse_evict_inode | `fi->nodeid` | ";
  for (std::string_view rest :
       {"`1` | after asking `fi->nlookup`",
        "`fi->nlookup` | after asking `fi->nlookup`, `a`"}) {
    EXPECT_THAT(ModuleWith(Row(absl::StrCat(kOfAnInode, rest), "7.4-")),
                IsOkAndHolds(HasSubstr("EvictForgetsAllEveryKernel == FALSE")))
        << rest;
  }
  // While it is mounted, each kernel does.
  EXPECT_THAT(
      ModuleWith(Row(absl::StrCat(kOfAnInode,
                                  "`fi->nlookup` | after asking `fi->nlookup`, "
                                  "`inode->i_sb->s_flags & SB_ACTIVE`, which "
                                  "is `a`"),
                     "6.18")),
      IsOkAndHolds(HasSubstr("EvictForgetsAllEveryKernel == TRUE")));
}

TEST(LookupsTextTest, ARowOfAnotherFormIsAnError) {
  for (
      std::string_view rest :
      {"lookup a.c:b | one", "lookup a.c:b | two | forgets=- | for=FUSE_LOOKUP",
       "lookup a.c:b | one; none if `c` | forgets=- | for=FUSE_LOOKUP",
       "lookup a.c:b | one; some if `reclen > nbytes` | forgets=- | for=FUSE_A",
       "lookup a.c:b | one | forgets=both | for=FUSE_LOOKUP",
       "lookup a.c:b | one | queue | for=FUSE_LOOKUP",
       "lookup a.c:b | one | forgets=- | FUSE_LOOKUP",
       "forget a.c:b | `fi->nodeid` | `1` | after asking `c`"}) {
    EXPECT_THAT(ModuleWith(Row(rest)), IsRefused("cannot read")) << rest;
  }
}

TEST(LookupsTextTest, AKernelWithoutRowsIsAnError) {
  EXPECT_THAT(ModuleOf(absl::StrCat(Row(kLookup, "6.18"), Row(kEvict))),
              IsRefused("7.4 has no row of a lookup"));
  EXPECT_THAT(ModuleOf(absl::StrCat(Row(kLookup), Row(kEvict, "6.18"))),
              IsRefused("7.4 has no row of an inode"));
  EXPECT_THAT(KernelLookupsModule({}), IsRefused("no kernel"));
}

}  // namespace
}  // namespace dcfs
