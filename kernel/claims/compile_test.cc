// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// No proof, and none tried: it runs clang, another program, and crux-llvm runs
// none.
#include <sys/wait.h>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/subprocess.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/bundle.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::HasSubstr;

// The arguments of compile.
struct Given {
  std::string bundle;
  std::string source;
  std::string claims;
  std::string clang;
  std::string out;
};

struct Outcome {
  int code = 0;
  std::string output;
};

absl::StatusOr<Outcome> Compile(std::vector<std::string> arguments) {
  arguments.insert(arguments.begin(), COMPILE_PATH);
  ASSIGN_OR_RETURN(
      bedrock::ProgramRun run,
      bedrock::RunProgram(COMPILE_PATH, arguments, bedrock::Capture::kOutput));
  return Outcome{.code = WEXITSTATUS(run.wait_status),
                 .output = std::move(run.output)};
}

absl::StatusOr<Outcome> Compile(const Given &given) {
  return Compile(std::vector<std::string>{
      given.bundle, given.source, given.claims, given.clang, given.out});
}

// What `compile` is called with: a kernel of one source, and `claims` about it.
// `name` is that of the files.
absl::StatusOr<Given> Arguments(std::string_view name,
                                std::string_view claims) {
  std::string out = absl::StrCat(::testing::TempDir(), "/", name, ".ll");
  std::string bundle = absl::StrCat(out, ".bundle");
  std::string source = absl::StrCat(out, ".c");
  RETURN_IF_ERROR(bedrock::WriteStringToFile(
      bundle, Bundled({{"/build/compile.log",
                        "  clang -c -o fs/fuse/dev.o /linux/fs/fuse/dev.c\n"},
                       {"/linux/fs/fuse/dev.c",
                        "static int twice(int n) { return n * 2; }\n"}})));
  RETURN_IF_ERROR(bedrock::WriteStringToFile(source, claims));
  return Given{.bundle = bundle,
               .source = "fs/fuse/dev.c",
               .claims = source,
               .clang = CLANG_PATH,
               .out = out};
}

TEST(CompileTest, GivesTheSourceAndItsClaimsAsTextAndLeavesNothingElse) {
  ASSERT_OK_AND_ASSIGN(
      Given given,
      Arguments("right",
                "#include \"dev.c\"\n"
                "int is_even(int n) { return twice(n) % 2 == 0; }\n"));
  ASSERT_OK_AND_ASSIGN(Outcome outcome, Compile(given));
  EXPECT_EQ(outcome.code, 0) << outcome.output;
  const std::string &out = given.out;
  EXPECT_THAT(
      bedrock::ReadFileToString(out),
      IsOkAndHolds(AllOf(HasSubstr("@is_even("), HasSubstr("@twice("))));
  EXPECT_THAT(
      bedrock::ReadFileToString(absl::StrCat(out, ".tree/linux/fs/fuse/dev.c")),
      StatusIs(absl::StatusCode::kNotFound));
}

TEST(CompileTest, HeadersAreBesideTheClaims) {
  ASSERT_OK_AND_ASSIGN(
      Given given,
      Arguments("shared",
                "#include \"shared.h\"\n"
                "#include \"dev.c\"\n"
                "int is_even(int n) { return twice(n) % TWO == 0; }\n"));
  std::string header = absl::StrCat(::testing::TempDir(), "/shared.h");
  ASSERT_THAT(bedrock::WriteStringToFile(header, "#define TWO 2\n"), IsOk());
  std::vector<std::string> arguments = {given.bundle, given.source,
                                        given.claims, given.clang, given.out};
  arguments.push_back(header);
  ASSERT_OK_AND_ASSIGN(Outcome outcome, Compile(arguments));
  EXPECT_EQ(outcome.code, 0) << outcome.output;
  arguments.back() = "no_header.h";
  ASSERT_OK_AND_ASSIGN(outcome, Compile(arguments));
  EXPECT_EQ(outcome.code, 1);
  EXPECT_THAT(outcome.output, HasSubstr("no_header.h"));
}

TEST(CompileTest, FailsWhereAnyPartOfItDoes) {
  ASSERT_OK_AND_ASSIGN(Given right,
                       Arguments("wrong", "#include \"missing.c\"\n"));
  struct Case {
    std::string Given::*changed;  // the argument that is another one
    std::string other;            // what it is
    std::string_view says;
  };
  std::vector<Case> cases = {
      {.changed = &Given::source,
       .other = right.source,
       .says = "INTERNAL: clang failed"},
      {.changed = &Given::bundle, .other = "no_bundle", .says = "no_bundle"},
      {.changed = &Given::bundle,
       .other = right.claims,
       .says = "compile: DATA_LOSS"},
      {.changed = &Given::source,
       .other = "fs/fuse/inode.c",
       .says = "fs/fuse/inode.c"},
      {.changed = &Given::claims, .other = "no_claims", .says = "no_claims"},
      {.changed = &Given::clang, .other = "no_clang", .says = "clang failed"},
      {.changed = &Given::out,
       .other = right.bundle + "/out",
       .says = "Not a directory"},
  };
  for (const auto &[changed, other, says] : cases) {
    SCOPED_TRACE(other);
    Given given = right;
    given.*changed = other;
    ASSERT_OK_AND_ASSIGN(Outcome outcome, Compile(given));
    EXPECT_EQ(outcome.code, 1);
    EXPECT_THAT(outcome.output, HasSubstr(says));
  }
  ASSERT_OK_AND_ASSIGN(Outcome outcome,
                       Compile(std::vector<std::string>{"bundle"}));
  EXPECT_EQ(outcome.code, 1);
  EXPECT_THAT(outcome.output, HasSubstr("usage: compile BUNDLE"));
}

}  // namespace
}  // namespace dcfs
