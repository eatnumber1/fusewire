// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/ring_threads.h"

#include <sched.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "bedrock/proc_file.h"
#include "bedrock/ret_check.h"
#include "bedrock/syscalls_process.h"
#include "fusewire/cpu_share.h"

namespace fusewire {

std::vector<RingThread> PlanRingThreads(int possible,
                                        std::span<const int> allowed) {
  std::vector<RingThread> threads;
  for (int cpu : allowed) {
    threads.push_back({.cpu = cpu,
                       .queues = {static_cast<uint16_t>(cpu)},
                       .threads = CpuShare::kMostThreads});
  }
  // For each of those, the queues of other CPUs.
  std::vector<RingThread> others;
  for (int cpu : allowed) others.push_back({.cpu = cpu, .queues = {}});
  for (int queue = 0; queue < possible; ++queue) {
    if (absl::c_linear_search(allowed, queue)) continue;
    auto nearest = std::ranges::min_element(
        others, {},
        [&](const RingThread &thread) { return std::abs(thread.cpu - queue); });
    nearest->queues.push_back(static_cast<uint16_t>(queue));
  }
  absl::c_copy_if(others, std::back_inserter(threads),
                  [](const RingThread &each) { return !each.queues.empty(); });
  return threads;
}

absl::StatusOr<int> PossibleCpus() {
  ASSIGN_OR_RETURN(std::string possible,
                   bedrock::ReadProcFile("/sys/devices/system/cpu/possible"));
  return CountCpus(possible);
}

absl::StatusOr<std::vector<RingThread>> RingThreadsHere() {
  ASSIGN_OR_RETURN(int count, PossibleCpus());
  ASSIGN_OR_RETURN(cpu_set_t mask, bedrock::syscalls::sched_getaffinity(0));
  constexpr size_t kBits = std::numeric_limits<uint64_t>::digits;
  // What CPU_ISSET reads: -Wunsafe-buffer-usage refuses that macro.
  auto words = std::bit_cast<std::array<uint64_t, CPU_SETSIZE / kBits>>(mask);
  std::vector<int> allowed;
  for (size_t cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if ((words.at(cpu / kBits) >> (cpu % kBits) & 1) != 0) {
      allowed.push_back(static_cast<int>(cpu));
    }
  }
  return PlanRingThreads(count, allowed);
}

absl::StatusOr<std::vector<RingThread>> OneRingThreadHere() {
  ASSIGN_OR_RETURN(int count, PossibleCpus());
  RingThread thread = {.cpu = bedrock::syscalls::sched_getcpu(), .queues = {}};
  for (int queue = 0; queue < count; ++queue) {
    thread.queues.push_back(static_cast<uint16_t>(queue));
  }
  return std::vector<RingThread>{std::move(thread)};
}

absl::StatusOr<int> CountCpus(std::string_view text) {
  int count = 0;
  for (std::string_view range :
       absl::StrSplit(absl::StripAsciiWhitespace(text), ',')) {
    std::pair<std::string_view, std::string_view> ends =
        absl::StrSplit(range, absl::MaxSplits('-', 1));
    int first = 0;
    RET_CHECK(absl::SimpleAtoi(ends.first, &first)) << text;
    int last = first;
    if (absl::StrContains(range, '-')) {
      RET_CHECK(absl::SimpleAtoi(ends.second, &last)) << text;
    }
    RET_CHECK(first <= last) << text;
    count += last - first + 1;
  }
  return count;
}

cpu_set_t OnlyCpu(int cpu) {
  constexpr size_t kBits = std::numeric_limits<uint64_t>::digits;
  // What CPU_SET writes: -Wunsafe-buffer-usage refuses that macro.
  std::array<uint64_t, CPU_SETSIZE / kBits> words = {};
  auto bit = static_cast<size_t>(cpu);
  words.at(bit / kBits) = uint64_t{1} << (bit % kBits);
  return std::bit_cast<cpu_set_t>(words);
}

}  // namespace fusewire
