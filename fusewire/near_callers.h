// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_NEAR_CALLERS_H_
#define FUSEWIRE_NEAR_CALLERS_H_

#include <sched.h>

#include <cstddef>
#include <cstdint>

#include "absl/status/status.h"

namespace fusewire {

// Has a thread run where the programs do that its requests are of. The kernel
// wakes a thread on another idle CPU than its waker's, unless it may run on
// that one alone, and such a wake takes several times as long as a request.
//
// All of it on that thread, which may set its affinity to a part of what it
// was, or back. If somebody else sets it, it is a part of that from then on. A
// real-time program that keeps the CPU to itself stops the thread.
class NearCallers {
 public:
  // The thread has got a request of the kernel's queue `queue`, which has the
  // number of the program's CPU.
  void Note(uint16_t queue) {
    if (requests_ == 0) queue_ = queue;
    if (queue != queue_) one_cpu_ = false;
    ++requests_;
  }

  // If there were kRequestsToFollow since it last did so: binds the thread to
  // the CPU of them all, or lets it run where it might before if they came from
  // several or if it may not run there. After a failure, which it logs, it lets
  // the thread go and does nothing more.
  void Follow() {
    if (follows_ && requests_ >= kRequestsToFollow) FollowLast();
  }

  // chosen: few enough to follow a program soon, and enough that the move,
  // which takes about as long as one wake on another CPU, costs each request
  // little.
  static constexpr size_t kRequestsToFollow = 16;

 private:
  static constexpr int kNoCpu = -1;

  void FollowLast();
  // To `cpu`, unless it is kNoCpu or the thread may not run there.
  absl::Status Bind(int cpu);

  // Since the last FollowLast.
  size_t requests_ = 0;
  // Of the first of them.
  uint16_t queue_ = 0;
  bool one_cpu_ = true;
  bool follows_ = true;
  int bound_ = kNoCpu;
  // Where the thread may run when it is not bound.
  cpu_set_t unbound_ = {};
};

}  // namespace fusewire

#endif  // FUSEWIRE_NEAR_CALLERS_H_
