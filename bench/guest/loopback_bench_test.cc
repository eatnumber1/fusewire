// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Every benchmark of //bench:loopback_bench runs, on all servers. No proof is
// possible: it is about two whole programs and the kernel between them.

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "bedrock/whole_file.h"
#include "fusewire/kernel_ring.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "test/qemu/guest/guest.h"
#include "test/qemu/spawn.h"

namespace {

using ::testing::HasSubstr;
using ::testing::Not;

constexpr std::string_view kByServer = "/test/data/loopback_by_server";

// Runs all, with `loopback` as the program that has passthrough.
absl::StatusOr<dcfs::SpawnResult> RunWith(std::string_view loopback) {
  RETURN_IF_ERROR(bedrock::WriteStringToFile(fusewire::kKernelRingSwitch, "1"));
  std::vector<std::string> argv = {"loopback_bench", std::string(loopback),
                                   std::string(kByServer),
                                   "/test/data/passthrough_hp", dcfs::TestTmp(),
                                   // Once each.
                                   "--benchmark_min_time=1x"};
  return dcfs::Spawn("/test/data/loopback_bench", argv);
}

TEST(LoopbackBenchTest, EveryBenchmarkRuns) {
  ASSERT_OK_AND_ASSIGN(dcfs::SpawnResult run, RunWith("/test/data/loopback"));
  EXPECT_EQ(run.wait_status, 0) << run.output;
  // What google/benchmark prints of one that failed.
  EXPECT_THAT(run.output, Not(HasSubstr("ERROR OCCURRED")));
  for (std::string_view name :
       {"GetAttributes", "GetAttributesWhileSyncing", "OpenAndClose",
        "LookUpMissing", "CreateAndUnlink", "Read4KiB", "Write4KiB", "Read1MiB",
        "Write1MiB"}) {
    for (std::string_view subject :
         {"source", "fusewire", "fusewire_passthrough", "libfuse",
          "libfuse_passthrough"}) {
      EXPECT_THAT(run.output, HasSubstr(absl::StrCat(name, "/", subject, "/")));
    }
  }
}

// No proof tried: it is about two whole programs and the kernel between them.
TEST(LoopbackBenchTest, AServerWithoutPassthroughIsNotMeasuredAsOneWithIt) {
  ASSERT_OK_AND_ASSIGN(dcfs::SpawnResult run, RunWith(kByServer));
  EXPECT_NE(run.wait_status, 0);
  EXPECT_THAT(run.output, HasSubstr("fusewire_passthrough has no passthrough"));
}

}  // namespace
