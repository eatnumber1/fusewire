// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/ring_threads.h"

#include <sched.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/status/status_matchers.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/cpu_share.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::testing::ElementsAre;
using ::testing::Not;

// The threads of `cpu` for its own queue.
RingThread OfItsOwn(uint16_t cpu) {
  return {.cpu = cpu, .queues = {cpu}, .threads = CpuShare::kMostThreads};
}

TEST(PlanRingThreadsTest, EachCpuServesItsOwnQueue) {
  EXPECT_THAT(PlanRingThreads(3, std::to_array({0, 1, 2})),
              ElementsAre(OfItsOwn(0), OfItsOwn(1), OfItsOwn(2)));
}

// No proof tried: crux-llvm has no stand-in for std::vector.
TEST(PlanRingThreadsTest, TheQueueOfACpuWithNoThreadGoesToOneMoreOnTheNearest) {
  // Between two that are as near, the lower.
  EXPECT_THAT(PlanRingThreads(8, std::to_array({2, 6})),
              ElementsAre(OfItsOwn(2), OfItsOwn(6),
                          RingThread{.cpu = 2, .queues = {0, 1, 3, 4}},
                          RingThread{.cpu = 6, .queues = {5, 7}}));
}

TEST(RingThreadsHereTest, EveryQueueHasOneThread) {
  ASSERT_OK_AND_ASSIGN(std::vector<RingThread> threads, RingThreadsHere());
  std::vector<int> queues;
  for (const RingThread &thread : threads) {
    queues.insert(queues.end(), thread.queues.begin(), thread.queues.end());
  }
  std::vector<int> all(queues.size());
  absl::c_iota(all, 0);
  EXPECT_THAT(queues, ::testing::UnorderedElementsAreArray(all));
  EXPECT_THAT(queues, Not(::testing::IsEmpty()));
}

TEST(RingThreadsHereTest, AThreadIsForACpuThatThisThreadMayUse) {
  constexpr size_t kBits = std::numeric_limits<uint64_t>::digits;
  ASSERT_OK_AND_ASSIGN(cpu_set_t before,
                       bedrock::syscalls::sched_getaffinity(0));
  ASSERT_OK_AND_ASSIGN(int count, PossibleCpus());
  std::vector<uint16_t> all(static_cast<size_t>(count));
  absl::c_iota(all, 0);
  std::vector<int> used;
  for (size_t bit = 0; bit < CPU_SETSIZE; ++bit) {
    int cpu = static_cast<int>(bit);
    // What CPU_SET writes: -Wunsafe-buffer-usage refuses that macro.
    std::array<uint64_t, CPU_SETSIZE / kBits> words = {};
    words.at(bit / kBits) = uint64_t{1} << (bit % kBits);
    // It fails for a CPU that is not there or not allowed.
    if (!bedrock::syscalls::sched_setaffinity(0,
                                              std::bit_cast<cpu_set_t>(words))
             .ok()) {
      continue;
    }
    used.push_back(cpu);
    ASSERT_EQ(sched_getcpu(), cpu);
    ASSERT_OK_AND_ASSIGN(std::vector<RingThread> threads, RingThreadsHere());
    EXPECT_THAT(threads,
                ::testing::Each(::testing::Field(&RingThread::cpu, cpu)));
    EXPECT_THAT(threads,
                ::testing::Contains(OfItsOwn(static_cast<uint16_t>(cpu))));
    EXPECT_THAT(
        OneRingThreadHere(),
        IsOkAndHolds(ElementsAre(RingThread{.cpu = cpu, .queues = all})));
  }
  EXPECT_THAT(used, Not(::testing::IsEmpty()));
  ASSERT_THAT(bedrock::syscalls::sched_setaffinity(0, before),
              ::absl_testing::IsOk());
}

TEST(CountCpusTest, CountsRangesAndSingleCpus) {
  EXPECT_THAT(CountCpus("0\n"), IsOkAndHolds(1));
  EXPECT_THAT(CountCpus("0-3\n"), IsOkAndHolds(4));
  EXPECT_THAT(CountCpus("0-3,8,10-11\n"), IsOkAndHolds(7));
}

TEST(CountCpusTest, RefusesWhatIsNoList) {
  for (std::string_view text : {"", "\n", "a", "0-", "3-0", "0,,1", "0-1-2"}) {
    EXPECT_THAT(CountCpus(text), Not(::absl_testing::IsOk())) << text;
  }
}

}  // namespace
}  // namespace fusewire
