// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// flag_words_text: a word has the flags of each kernel, every bit where a store
// is not of a flag, and OPEN's only where O_TRUNC may be in the request.
// No proof: what is claimed is of every text, and crux-llvm runs code that
// splits a table on the heap for one given text only, which these tests do
// natively. None tried.
#include "proofs/flag_words_text.h"

#include <linux/fuse.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::HasSubstr;
using ::testing::Not;

// The header for two releases that have `rows`.
absl::StatusOr<std::string> HeaderOf(std::string_view rows,
                                     uint64_t granted = 0) {
  ASSIGN_OR_RETURN(
      std::vector<ReleaseTable> tables,
      SplitTables(absl::StrCat("releases 6.18\nreleases 7.4\n", rows)));
  return FlagWordsHeader(tables, granted);
}

auto IsRefused(std::string_view why) {
  return StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(why));
}

TEST(FlagWordsTextTest, AWordHasTheFlagsOfEachKernel) {
  EXPECT_THAT(
      HeaderOf("6.18- field fuse_a_in.b is 0 or stored | by=f.c:g, f.c:h\n"
               "6.18- f.c:g stores fuse_a_in.b as |= `X`, which is `(1 << 0)` "
               "when `a`, which is `b`; or `Y`, which is `(1 << 1)`; or `0`\n"
               "6.18- field fuse_a_in.c is 0 or stored | by=f.c:g\n"
               "6.18- f.c:g stores fuse_a_in.c as `x ? F : 0`, which is "
               "`x ? (1 << 3) : 0`\n"
               "6.18 f.c:h stores fuse_a_in.b as &= `~X`\n"
               "7.4- f.c:h stores fuse_a_in.b as |= `Z`, which is `(1 << 4)`\n"
               "6.18- field fuse_a_in.zero is 0\n"),
      IsOkAndHolds(
          AllOf(HasSubstr("// 1 << 4 only by 7.4:\ntemplate"),
                Not(HasSubstr("// 1 << 0")),
                HasSubstr("kBitsOfAnyKernel<&fuse_a_in::b> = 19;"),
                HasSubstr("kBitsOfAnyKernel<&fuse_a_in::c> = 8;"),
                HasSubstr("kBitsOfAnyKernel<&fuse_a_in::zero> = 0;"))));
}

TEST(FlagWordsTextTest, AWordThatOneKernelDoesNotSayMayHaveEveryBit) {
  constexpr std::string_view kFlag = "|= `X`, which is `(1 << 0)`";
  for (std::string_view other :
       {"`flags`", "|= `X | Y`, which is `(1 << 0)`", "|= `X`",
        "|= `X`, which is `(1 << 64)`", "|= `X`, which is `(1 << 0)` | `c`",
        "|= `X`, which is `(1 << 0)`; or `c`",
        "`a ? X : Y`, which is `a ? (1 << 0) : (1 << 1)`",
        "`a ? b : c ? X : 0`, which is `a ? b : c ? (1 << 0) : 0`"}) {
    EXPECT_THAT(HeaderOf(absl::StrCat(
                    "6.18- field fuse_a_in.b is 0 or stored | by=f.c:g\n",
                    "6.18 f.c:g stores fuse_a_in.b as ", kFlag, "\n",
                    "7.4- f.c:g stores fuse_a_in.b as ", other, "\n")),
                IsOkAndHolds(Not(HasSubstr("fuse_a_in"))))
        << other;
  }
  // A store without its row, a row that names no function, a field that one
  // kernel has no row of, and a field of a struct in the struct.
  EXPECT_THAT(HeaderOf(absl::StrCat(
                  "6.18- field fuse_a_in.b is 0 or stored | by=f.c:g, f.c:h\n"
                  "6.18- f.c:g stores fuse_a_in.b as ",
                  kFlag, "\n6.18 field fuse_a_in.once is 0\n",
                  "6.18- field fuse_a_in.nobody is 0 or stored\n",
                  "6.18- field fuse_a_in.in.b is 0\n")),
              IsOkAndHolds(Not(HasSubstr("fuse_a_in"))));
}

// What the kernels have of OPEN, and the word with and without its flag.
constexpr std::string_view kOpen =
    "6.18- field fuse_open_in.open_flags is 0 or stored | "
    "by=fs/fuse/file.c:fuse_send_open\n"
    "6.18- fs/fuse/file.c:fuse_send_open stores fuse_open_in.flags as "
    "`open_flags & ~(O_CREAT | O_EXCL | O_NOCTTY)`; or &= `~O_TRUNC` when "
    "`!fm->fc->atomic_o_trunc`\n"
    "6.18- fs/fuse/file.c:fuse_send_open stores fuse_open_in.open_flags as |= "
    "`K`, which is `(1 << 0)` when `a && (inarg.flags & O_TRUNC) && b`, which "
    "is `c`\n"
    "6.18- init sets f.c:g | fuse_conn.atomic_o_trunc=1 | if "
    "FUSE_ATOMIC_O_TRUNC && fuse_init_out.minor >= 6\n";
constexpr std::string_view kNever = "<&fuse_open_in::open_flags> = 0;";
constexpr std::string_view kMay = "<&fuse_open_in::open_flags> = 1;";

TEST(FlagWordsTextTest, AnOpenHasItsFlagOnlyWhereOTruncMayCome) {
  EXPECT_THAT(HeaderOf(kOpen, ~uint64_t{FUSE_ATOMIC_O_TRUNC}),
              IsOkAndHolds(HasSubstr(kNever)));
  EXPECT_THAT(HeaderOf(kOpen, FUSE_ATOMIC_O_TRUNC),
              IsOkAndHolds(HasSubstr(kMay)));
}

TEST(FlagWordsTextTest, AnOpenMayHaveItsFlagIfARowIsOtherwise) {
  struct Change {
    std::string_view from;
    std::string_view to;
  };
  for (const auto &[from, to] : std::vector<Change>{
           {.from = "; or &= `~O_TRUNC` when `!fm->fc->atomic_o_trunc`",
            .to = ""},
           {.from = "a && (inarg.flags & O_TRUNC) && b", .to = "a && b"},
           {.from = "a && (inarg.flags", .to = "a || b && (inarg.flags"},
           {.from = "if FUSE_ATOMIC_O_TRUNC && ", .to = "if "},
           {.from = "if FUSE_ATOMIC_O_TRUNC && ",
            .to = "if A || FUSE_ATOMIC_O_TRUNC && "},
           {.from = "if FUSE_ATOMIC_O_TRUNC && fuse_init_out.minor >= 6",
            .to = "always"},
           {.from = "fuse_conn.atomic_o_trunc", .to = "fuse_conn.other"}}) {
    EXPECT_THAT(HeaderOf(absl::StrReplaceAll(kOpen, {{from, to}})),
                IsOkAndHolds(HasSubstr(kMay)))
        << from;
  }
}

TEST(FlagWordsTextTest, AKernelWithoutARowIsAnError) {
  EXPECT_THAT(HeaderOf("6.18 field fuse_a_in.b is 0\n7.4- other row\n"),
              IsRefused("7.4 has no row of a field"));
  EXPECT_THAT(FlagWordsHeader({}, 0), IsRefused("no kernel"));
}

TEST(FlagWordsTextTest, ASecondRowOfAStoreIsAnError) {
  EXPECT_THAT(
      HeaderOf("6.18- field fuse_a_in.b is 0 or stored | by=f.c:g\n"
               "6.18- f.c:g stores fuse_a_in.b as `0`\n"
               "7.4- f.c:g stores fuse_a_in.b as `flags`\n"),
      IsRefused("7.4 has two rows of what f.c:g stores in fuse_a_in.b"));
}

}  // namespace
}  // namespace dcfs
