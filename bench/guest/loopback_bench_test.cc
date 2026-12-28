// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Every benchmark of //bench:loopback_bench runs, on both servers. No proof is
// possible: it is about two whole programs and the kernel between them.

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status_matchers.h"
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

TEST(LoopbackBenchTest, EveryBenchmarkRuns) {
  ASSERT_THAT(bedrock::WriteStringToFile(fusewire::kKernelRingSwitch, "1"),
              absl_testing::IsOk());
  std::vector<std::string> argv = {"loopback_bench", "/test/data/loopback",
                                   "/test/data/passthrough_hp", dcfs::TestTmp(),
                                   // Once each.
                                   "--benchmark_min_time=1x"};
  ASSERT_OK_AND_ASSIGN(dcfs::SpawnResult run,
                       dcfs::Spawn("/test/data/loopback_bench", argv));
  EXPECT_EQ(run.wait_status, 0) << run.output;
  // What google/benchmark prints of one that failed.
  EXPECT_THAT(run.output, Not(HasSubstr("ERROR OCCURRED")));
  for (std::string_view name :
       {"GetAttributes", "GetAttributesWhileSyncing", "OpenAndClose",
        "LookUpMissing", "CreateAndUnlink", "Read4KiB", "Write4KiB", "Read1MiB",
        "Write1MiB"}) {
    for (std::string_view subject : {"source", "fusewire", "libfuse"}) {
      EXPECT_THAT(run.output, HasSubstr(absl::StrCat(name, "/", subject, "/")));
    }
  }
}

}  // namespace
