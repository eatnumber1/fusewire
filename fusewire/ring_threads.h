// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Which threads a server has, and which of the kernel's queues each serves.
#ifndef FUSEWIRE_RING_THREADS_H_
#define FUSEWIRE_RING_THREADS_H_

#include <sched.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"

namespace fusewire {

// One thread, or several that serve the same queue, and the queues.
struct RingThread {
  // The CPU it stays on.
  int cpu = 0;
  std::vector<uint16_t> queues;
  // How many threads there are, at most CpuShare::kMostThreads. More than one
  // only for the one queue of `cpu`.
  size_t threads = 1;

  friend bool operator==(const RingThread &, const RingThread &) = default;
};

// Threads for each CPU in `allowed`, which has at least one, as many as can
// share its queue. The kernel has a queue for each CPU that the machine can
// have, `possible` of them, and serves no request until all are registered
// (fs/fuse/dev_uring.c:is_ring_ready, Linux v6.18). So the queue of a CPU that
// is offline, or not allowed, goes to one thread more on the CPU with the
// nearest number, and of two such on the first. That one has no other queue,
// and makes no call that blocks, since a thread can empty its slots only in the
// queue of its CPU.
std::vector<RingThread> PlanRingThreads(int possible,
                                        std::span<const int> allowed);

// How many CPUs this machine can have, which is how many queues the kernel has.
absl::StatusOr<int> PossibleCpus();

// The plan for this machine and the CPUs that this thread may use.
absl::StatusOr<std::vector<RingThread>> RingThreadsHere();

// One thread for every queue, on the CPU that this thread is on: for a server
// that must not run on two threads at once. It makes no call that blocks.
absl::StatusOr<std::vector<RingThread>> OneRingThreadHere();

// The mask with the one CPU `cpu`, which is below CPU_SETSIZE.
cpu_set_t OnlyCpu(int cpu);

// How many CPUs the list `text` has, which is in the form of
// /sys/devices/system/cpu/possible: "0-3,8\n".
absl::StatusOr<int> CountCpus(std::string_view text);

}  // namespace fusewire

#endif  // FUSEWIRE_RING_THREADS_H_
