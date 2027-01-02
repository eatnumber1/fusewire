// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// No proof, and none tried: crux-llvm stops in absl::btree_map, which takes
// pointers for numbers.
#include "kernel/claims/unit.h"

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/bundle.h"

namespace dcfs {
namespace {

using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Pair;

Files Kernel() {
  return {
      {"/build/compile.log",
       "  clang -nostdinc -I/linux/include -I./include -Ifs/fuse -I/build/uapi "
       "-I /linux/fs/fuse -I fs "
       "-include /linux/include/k.h -fmacro-prefix-map=/linux/= "
       "-DF='\"a/linux\"' "
       "-DG=/linuxes -c -o fs/fuse/dev.o /linux/fs/fuse/dev.c\n"},
      {"/linux/fs/fuse/dev.c", "int f;\n"}};
}

TEST(ClaimUnitTest, IsTheSourceOfTheKernelWithTheClaimsBesideIt) {
  ASSERT_OK_AND_ASSIGN(
      ClaimUnit unit,
      ClaimUnitOf(Kernel(), "fs/fuse/dev.c", "#include \"dev.c\"\n",
                  {{"shared.h", "int g;\n"}}, "t"));
  EXPECT_THAT(
      unit.files,
      ElementsAre(Pair("t/build/compile.log", HasSubstr("-nostdinc")),
                  Pair("t/linux/fs/fuse/claims.c", "#include \"dev.c\"\n"),
                  Pair("t/linux/fs/fuse/dev.c", "int f;\n"),
                  Pair("t/linux/fs/fuse/shared.h", "int g;\n")));
  EXPECT_THAT(
      unit.arguments,
      ElementsAre("-nostdinc", "-It/linux/include", "-It/build/./include",
                  "-It/build/fs/fuse", "-It/build/uapi", "-It/linux/fs/fuse",
                  "-It/build/fs", "-include", "t/linux/include/k.h",
                  "-fmacro-prefix-map=t/linux/=", "-DF=\"a/linux\"",
                  "-DG=/linuxes", "-Xclang", "-disable-llvm-passes",
                  "-fno-discard-value-names", "-fno-strict-aliasing", "-g0",
                  "-S", "-emit-llvm", "t/linux/fs/fuse/claims.c"));
}

TEST(ClaimUnitTest, AKernelThatDoesNotBuildTheSourceIsAnError) {
  EXPECT_THAT(ClaimUnitOf(Kernel(), "fs/fuse/inode.c", "", {}, "t"),
              StatusIs(absl::StatusCode::kNotFound, HasSubstr("inode.c")));
  EXPECT_THAT(ClaimUnitOf({}, "fs/fuse/dev.c", "", {}, "t"),
              StatusIs(absl::StatusCode::kNotFound, HasSubstr("compile.log")));
}

TEST(ClaimUnitTest, TheClaimsDoNotReplaceAFileOfTheKernel) {
  Files kernel = Kernel();
  kernel["/linux/fs/fuse/claims.c"] = "";
  EXPECT_THAT(ClaimUnitOf(kernel, "fs/fuse/dev.c", "", {}, "t"),
              StatusIs(absl::StatusCode::kAlreadyExists,
                       HasSubstr("t/linux/fs/fuse/claims.c")));
  EXPECT_THAT(ClaimUnitOf(Kernel(), "fs/fuse/dev.c", "", {{"dev.c", ""}}, "t"),
              StatusIs(absl::StatusCode::kAlreadyExists,
                       HasSubstr("t/linux/fs/fuse/dev.c")));
}

}  // namespace
}  // namespace dcfs
