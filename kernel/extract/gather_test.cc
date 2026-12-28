// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// There is no proof of this: what is gathered is what Clang's preprocessor
// opens, and no prover of ours reads Clang.
#include "kernel/extract/gather.h"

#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/bundle.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/VirtualFileSystem.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::HasSubstr;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

// What is gathered of a disk with `files`.
absl::StatusOr<Files> Gather(const Files &files,
                             const std::vector<std::string> &wanted) {
  auto disk = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
  for (const auto &[path, text] : files) {
    disk->addFile(path, /*ModificationTime=*/0,
                  llvm::MemoryBuffer::getMemBufferCopy(text));
  }
  return Gathered(
      disk, {.source = "/t/src", .build = "/t/build", .log = "/t/log"}, wanted);
}

constexpr char kLog[] =
    "make: Entering directory '/t/build'\n"
    "clang -I/t/src/include -I./generated -include /t/src/include/k.h -c -o "
    "b.o /t/src/fs/b.c\n"
    "clang -I/t/src/include -c -o a.o /t/src/fs/a.c\n";

TEST(GatherTest, TheSourcesAndWhatTheyIncludeAreThereByOtherNames) {
  EXPECT_THAT(
      Gather({{"/t/log", kLog},
              {"/t/src/fs/a.c", "#include \"../fs/a.h\"\n"},
              {"/t/src/fs/a.h", ""},
              {"/t/src/fs/b.c", "#include <auto.h>\n#include <sys.h>\n"},
              {"/t/src/include/k.h", ""},
              {"/t/src/include/sys.h", ""},
              {"/t/src/include/unused.h", ""},
              {"/t/build/generated/auto.h", "// of /t/src/x and /t/build/y\n"}},
             {}),
      IsOkAndHolds(UnorderedElementsAre(
          Pair("/build/compile.log",
               "clang -I/linux/include -I./generated -include "
               "/linux/include/k.h -c -o b.o /linux/fs/b.c\n"
               "clang -I/linux/include -c -o a.o /linux/fs/a.c\n"),
          Pair("/linux/fs/a.c", "#include \"../fs/a.h\"\n"),
          Pair("/linux/fs/a.h", ""),
          Pair("/linux/fs/b.c", "#include <auto.h>\n#include <sys.h>\n"),
          Pair("/linux/include/k.h", ""), Pair("/linux/include/sys.h", ""),
          Pair("/build/generated/auto.h", "// of /linux/x and /build/y\n"))));
}

TEST(GatherTest, TheFilesWantedAreThereAndOneTheKernelLacksIsNot) {
  EXPECT_THAT(Gather({{"/t/log", "clang -c -o a.o /t/src/fs/a.c\n"},
                      {"/t/src/fs/a.c", ""},
                      {"/t/src/fs/not_built.c", ""},
                      {"/t/src/fs/x.h", ""},
                      {"/t/src/fs/deeper/z.c", ""},
                      {"/t/src/lib/iter.c", "#include \"no.h\"\n"}},
                     {"fs", "lib/iter.c", "lib/gone.c"}),
              IsOkAndHolds(UnorderedElementsAre(
                  Pair("/build/compile.log", "clang -c -o a.o /linux/fs/a.c\n"),
                  Pair("/linux/fs/a.c", ""), Pair("/linux/fs/not_built.c", ""),
                  Pair("/linux/lib/iter.c", "#include \"no.h\"\n"))));
}

TEST(GatherTest, ATreeThatIsNotAsItsLogSaysIsAnError) {
  EXPECT_THAT(Gather({{"/t/src/fs/a.c", ""}}, {}),
              StatusIs(absl::StatusCode::kNotFound, HasSubstr("/t/log")));
  EXPECT_THAT(Gather({{"/t/log", "make: Nothing to be done\n"}}, {}),
              StatusIs(absl::StatusCode::kNotFound,
                       HasSubstr("no compile command in /t/log")));
  EXPECT_THAT(Gather({{"/t/log", "clang -c -o a.o /t/src/fs/a.c\n"}}, {}),
              StatusIs(absl::StatusCode::kNotFound, HasSubstr("fs/a.c")));
  EXPECT_THAT(Gather({{"/t/log", "clang -c -o a.o /t/src/fs/a.c\n"},
                      {"/t/src/fs/a.c", "#include \"gone.h\"\n"}},
                     {}),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("could not preprocess /t/src/fs/a.c")));
  EXPECT_THAT(
      Gathered(llvm::vfs::createPhysicalFileSystem(),
               {.source = "/t/src", .build = "/no/such/build", .log = "/t/log"},
               {}),
      StatusIs(absl::StatusCode::kNotFound, HasSubstr("/no/such/build")));
}

}  // namespace
}  // namespace dcfs
