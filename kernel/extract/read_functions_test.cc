// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a person read is bound to the text that was read (read_functions.h).
#include "kernel/extract/read_functions.h"

#include <cstddef>
#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "bedrock/status.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::absl_testing::StatusIs;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

constexpr std::string_view kSource = R"(
int copy(char *to);
static inline int
copy(char *to)
{
	*to = 1;   return 0;
}
int my_copy(char *to)
{
	if (copy(to))
		return copy(to);
}
int one_line(void) { return 1; }
)";

TEST(ReadFunctionsTest, ADefinitionIsItsTextWhateverItsSpaces) {
  EXPECT_EQ(DefinitionsOf(kSource, "copy"),
            "copy(char *to) { *to = 1; return 0; }");
  EXPECT_EQ(DefinitionsOf(kSource, "my_copy"),
            "int my_copy(char *to) { if (copy(to)) return copy(to); }");
  EXPECT_EQ(DefinitionsOf("a(x)\n{\n}\na(y)\n{\n}\n", "a"),
            "a(x) { } a(y) { }");
  EXPECT_THAT(DefinitionsOf(kSource, "other"), IsEmpty());
  EXPECT_EQ(DefinitionsOf("__a(x)\n{\n}\n", "__a"), "__a(x) { }");
  // Another's, whose name ends in it.
  EXPECT_THAT(DefinitionsOf("xa(y)\n{\n}\n", "a"), IsEmpty());
  // Not of the form the kernel writes, or cut short: read as none.
  EXPECT_THAT(DefinitionsOf(kSource, "one_line"), IsEmpty());
  EXPECT_THAT(DefinitionsOf("a(x)\n{", "a"), IsEmpty());
}

absl::StatusOr<ReadFunctions> Read(std::string_view list,
                                   std::string_view source = kSource) {
  return ReadIn(list, [&](const std::string &file) {
    return file == "a.c"
               ? absl::StatusOr<std::string>(source)
               : absl::StatusOr<std::string>(NotFoundErrorBuilder() << file);
  });
}

// The line that `list` asks for.
std::string Asked(std::string_view list) {
  absl::StatusOr<ReadFunctions> read = Read(list);
  EXPECT_THAT(read, StatusIs(absl::StatusCode::kFailedPrecondition));
  std::string text = absl::StrCat(read.status());
  size_t start = text.find("\ndigest ") + 1;
  return text.substr(start, text.find('\n', start) - start);
}

constexpr std::string_view kCopy = "read copy | out 1 | a.c:copy | copies\n";

TEST(ReadFunctionsTest, ACopierHasItsBytesByAnArgument) {
  constexpr std::string_view kCopier = "read copy | copier 1 | a.c:copy | c\n";
  absl::StatusOr<ReadFunctions> read =
      Read(absl::StrCat(kCopier, Asked(kCopier)));
  ASSERT_THAT(read, absl_testing::IsOk());
  EXPECT_EQ(read->at("copy").does, ReadFunction::Does::kCopier);
  EXPECT_EQ(read->at("copy").bytes, 1U);
}

TEST(ReadFunctionsTest, AMacroIsItsLines) {
  // Written with `@`: a line of this file that starts with `#` is its own.
  std::string macros = absl::StrReplaceAll(R"(
@define MASK \
	(ONE | \
	 TWO)
@define MASK_OF 3
@define MASKS 5
@define FEW 4)",
                                           {{"@", "#"}});
  EXPECT_EQ(DefinitionsOf(macros, "MASK"), R"(#define MASK \ (ONE | \ TWO))");
  EXPECT_EQ(DefinitionsOf(macros, "MASK_OF"), "#define MASK_OF 3");
  EXPECT_EQ(DefinitionsOf(macros, "FEW"), "#define FEW 4");
  EXPECT_EQ(DefinitionsOf("#define F(x) x\n#define E", "F"), "#define F(x) x");
  EXPECT_EQ(DefinitionsOf("#define F(x) x\n#define E", "E"), "#define E");
  EXPECT_THAT(DefinitionsOf(macros, "ONE"), IsEmpty());
}

TEST(ReadFunctionsTest, ARuleHasItsWords) {
  constexpr std::string_view kRule =
      "read no-copy | rule | a.c:copy | it is not copied\n";
  absl::StatusOr<ReadFunctions> read = Read(absl::StrCat(kRule, Asked(kRule)));
  ASSERT_THAT(read, absl_testing::IsOk());
  EXPECT_EQ(read->at("no-copy").does, ReadFunction::Does::kRule);
  EXPECT_EQ(read->at("no-copy").words, "it is not copied");
}

TEST(ReadFunctionsTest, AFunctionIsReadAsItIs) {
  std::string list = absl::StrCat(kCopy, Asked(kCopy));
  absl::StatusOr<ReadFunctions> read = Read(list);
  ASSERT_THAT(read, absl_testing::IsOk());
  ASSERT_TRUE(read->contains("copy"));
  EXPECT_EQ(read->at("copy").does, ReadFunction::Does::kOut);
  EXPECT_EQ(read->at("copy").bytes, 1U);
  // Another body, and the digest of another.
  EXPECT_THAT(Read(list, "int copy(char *to)\n{\n\treturn 1;\n}\n"),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("digest copy ")));
  EXPECT_THAT(Read(absl::StrCat(kCopy, "digest copy 00")),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  // Each text that was read is one a kernel may have.
  EXPECT_THAT(Read(absl::StrCat(list, "\ndigest copy 00")),
              absl_testing::IsOk());
}

// What it calls is read with it, and asks to be read again as well.
TEST(ReadFunctionsTest, WhatWasReadWithItCounts) {
  constexpr std::string_view kBoth =
      "read my_copy | in | a.c:my_copy a.c:copy | copies\n";
  constexpr std::string_view kAlone = "read my_copy | in | a.c:my_copy | c\n";
  EXPECT_NE(Asked(kBoth), Asked(kAlone));
}

TEST(ReadFunctionsTest, AKernelMayHaveNoSuchFunction) {
  constexpr std::string_view kNone = "read other | nothing | a.c:other? | x\n";
  EXPECT_THAT(Read(kNone), absl_testing::IsOkAndHolds(IsEmpty()));
  for (std::string_view source : {"a.c:other", "b.c:copy"}) {
    EXPECT_THAT(
        Read(absl::StrCat("read other | nothing | ", source, " | x")),
        StatusIs(absl::StatusCode::kNotFound, HasSubstr(std::string(source))));
  }
}

// No proof: what is asked is which text of a kernel stands for a rule, and the
// kernel's texts are the input. None tried.
TEST(ReadFunctionsTest, ARuleHasAFunctionInEachKernel) {
  constexpr std::string_view kNone =
      "read no-copy | rule | a.c:other? a.c:another? | it is not copied\n";
  EXPECT_THAT(Read(kNone),
              StatusIs(absl::StatusCode::kNotFound, HasSubstr("no-copy")));
}

TEST(ReadFunctionsTest, ALineOfNoFormIsAnError) {
  for (std::string_view line :
       {"read copy | out 1 | a.c:copy", "read copy | out | a.c:copy | x",
        "read copy | in 1 | a.c:copy | x", "read copy | out x | a.c:copy | x",
        "read copy | sideways | a.c:copy | x", "digest copy", "digest copy 1 2",
        "k copy 1", "digest copy 1"}) {
    EXPECT_THAT(Read(line), StatusIs(absl::StatusCode::kInvalidArgument))
        << line;
  }
}

}  // namespace
}  // namespace dcfs
