// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/end_unproved.h"

#include <string_view>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/kernel_functions.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::Pair;

TEST(ParseUnprovedTest, ReadsEachKindOfFact) {
  absl::StatusOr<UnprovedFacts> facts = ParseUnproved(
      "# why\n\n"
      "a | makes | a.h | void *(int) | it is new\n"
      "b | reads | b.h | void (int *) | it writes nothing\n"
      "c | frees | c.h | void (void *) | it frees it\n"
      "d | at-most 2 | d.h | long (int, int, long) | it is no more\n"
      "e | takes-alone | e.h | bool (int *) | nobody else has it\n"
      "f | keeps-to-part | f.h | void (int *) | it writes no other\n");
  ASSERT_THAT(facts, IsOk());
  auto is = [](std::string_view name, Handling does) {
    return AllOf(Field(&KernelFunction::name, name),
                 Field(&KernelFunction::does, does));
  };
  EXPECT_THAT(facts->functions, ElementsAre(is("a", Handling::kMakes),
                                            is("b", Handling::kReads),
                                            is("c", Handling::kFrees)));
  EXPECT_THAT(facts->at_most,
              ElementsAre(Pair(Field(&KernelFunction::type,
                                     "long (int, int, long)"),
                               2)));
  EXPECT_THAT(facts->takes_alone,
              ElementsAre(Field(&KernelFunction::header, "e.h")));
  EXPECT_THAT(facts->keeps_to_part,
              ElementsAre(Field(&KernelFunction::header, "f.h")));
}

TEST(ParseUnprovedTest, RefusesAnotherLine) {
  for (std::string_view line : {
           "a | makes | a.h | void *(int)",
           "a | makes | a.h | void *(int) | ",
           "a | keeps | a.h | void *(int) | it is new",
           "a | at-most | a.h | void *(int) | it is new",
           "a | at-most x | a.h | void *(int) | it is new",
       }) {
    EXPECT_THAT(ParseUnproved(line),
                StatusIs(absl::StatusCode::kInvalidArgument))
        << line;
  }
}

}  // namespace
}  // namespace dcfs
