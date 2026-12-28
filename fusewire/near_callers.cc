// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/near_callers.h"

#include <sched.h>

#include <bit>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "bedrock/cpu_set.h"
#include "bedrock/status.h"
#include "bedrock/syscalls_process.h"

namespace fusewire {

namespace {

bool AreSame(const cpu_set_t &set, const cpu_set_t &other) {
  return std::bit_cast<bedrock::CpuSetWords>(set) ==
         std::bit_cast<bedrock::CpuSetWords>(other);
}

}  // namespace

void NearCallers::FollowLast() {
  requests_ = 0;
  int cpu = std::exchange(one_cpu_, true) ? queue_ : kNoCpu;
  if (cpu == bound_) return;
  absl::Status bound = Bind(cpu);
  follows_ = bound.ok();
  if (follows_) return;
  bedrock::LogIfFailed(bound, "a thread's way to the CPU of its callers");
  // The process may have lost CPUs of `unbound_` since, and this uses what is
  // left of them.
  if (bound_ != kNoCpu) {
    bedrock::LogIfFailed(bedrock::syscalls::sched_setaffinity(0, unbound_),
                         "the other CPUs of a thread that was bound to one");
  }
}

absl::Status NearCallers::Bind(int cpu) {
  ASSIGN_OR_RETURN(cpu_set_t now, bedrock::syscalls::sched_getaffinity(0));
  // Not what this set, so it is somebody else's.
  if (!AreSame(now, bedrock::CpuSetOf(bound_))) unbound_ = now;
  cpu_set_t near = bedrock::CpuSetOf(cpu);
  bool may_run_there = bedrock::HaveACpuInCommon(unbound_, near);
  RETURN_IF_ERROR(
      bedrock::syscalls::sched_setaffinity(0, may_run_there ? near : unbound_));
  bound_ = may_run_there ? cpu : kNoCpu;
  return absl::OkStatus();
}

}  // namespace fusewire
