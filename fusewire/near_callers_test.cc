// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/near_callers.h"

#include <sched.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

#include "absl/functional/function_ref.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/cpu_set.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/thread.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;

// The CPUs that this thread may run on.
absl::StatusOr<std::vector<uint16_t>> Allowed() {
  absl::StatusOr<cpu_set_t> found = bedrock::syscalls::sched_getaffinity(0);
  if (!found.ok()) return found.status();
  std::vector<uint16_t> cpus;
  for (uint16_t cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (bedrock::HaveACpuInCommon(*found, bedrock::CpuSetOf(cpu))) {
      cpus.push_back(cpu);
    }
  }
  return cpus;
}

// Runs `body` on a thread of its own, whose affinity ends with it.
void OnAThread(absl::FunctionRef<void()> body) {
  absl::StatusOr<bedrock::Thread> thread =
      bedrock::Thread::Start({.name = "server"}, body);
  EXPECT_THAT(thread, IsOk());
}

// Notes requests until Follow looks at them, from `queues` in turn.
void Serve(NearCallers &callers, std::initializer_list<uint16_t> queues) {
  for (size_t i = 0; i < NearCallers::kRequestsToFollow; i += queues.size()) {
    for (uint16_t queue : queues) callers.Note(queue);
  }
  callers.Follow();
}

// No proof tried: crux-llvm runs no kernel, whose answers these are.
TEST(NearCallersTest, AThreadIsBoundWhileItsCallersAreOnOneCpu) {
  OnAThread([] {
    ASSERT_OK_AND_ASSIGN(std::vector<uint16_t> all, Allowed());
    uint16_t first = all.front();
    uint16_t last = all.back();
    NearCallers callers;
    callers.Note(first);
    callers.Follow();
    EXPECT_THAT(Allowed(), IsOkAndHolds(ElementsAreArray(all)));
    Serve(callers, {first});
    EXPECT_THAT(Allowed(), IsOkAndHolds(ElementsAre(first)));
    Serve(callers, {last});
    EXPECT_THAT(Allowed(), IsOkAndHolds(ElementsAre(last)));
    // No machine that runs this has the last CPU that a set can hold.
    Serve(callers, {CPU_SETSIZE - 1});
    EXPECT_THAT(Allowed(), IsOkAndHolds(ElementsAreArray(all)));
    Serve(callers, {first});
    Serve(callers, {first, CPU_SETSIZE - 1});
    EXPECT_THAT(Allowed(), IsOkAndHolds(ElementsAreArray(all)));
  });
}

// No proof tried: as above.
TEST(NearCallersTest, AnAffinityThatSomebodySetsMeanwhileHolds) {
  OnAThread([] {
    ASSERT_OK_AND_ASSIGN(std::vector<uint16_t> all, Allowed());
    if (all.size() < 2) GTEST_SKIP() << "it takes two CPUs";
    uint16_t first = all.front();
    uint16_t last = all.back();
    NearCallers callers;
    Serve(callers, {first});
    ASSERT_THAT(
        bedrock::syscalls::sched_setaffinity(0, bedrock::CpuSetOf(last)),
        IsOk());
    Serve(callers, {first, last});
    EXPECT_THAT(Allowed(), IsOkAndHolds(ElementsAre(last)));
    Serve(callers, {first});
    EXPECT_THAT(Allowed(), IsOkAndHolds(ElementsAre(last)));
  });
}

}  // namespace
}  // namespace fusewire
