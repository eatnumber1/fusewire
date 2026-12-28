// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Requests that a server has the kernel send it.
#ifndef FUSEWIRE_OWN_REQUESTS_H_
#define FUSEWIRE_OWN_REQUESTS_H_

#include <linux/fuse.h>
#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <list>
#include <optional>
#include <span>

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/thread.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"

namespace fusewire {

// clang needs it for the `!mutex_` of an annotation.
using co::operator!;

// `server`, with requests of our own that it does not see. Each is a
// FUSE_STATFS for ustat(2), the one call that reaches a mount by number: a path
// or a descriptor would have to be found, and would keep the mount busy. It
// waits while something holds the mount's superblock for itself, as a remount
// does. On any thread. `server` outlives this.
class OwnRequests final : public RequestServer {
 public:
  // `mount` is the st_dev of the mount's files. The mount was made in the pid
  // namespace of this process: that is whose ids its requests have.
  OwnRequests(RequestServer &server, dev_t mount)
      : server_(server), mount_(mount) {}
  OwnRequests(const OwnRequests &) = delete;
  OwnRequests &operator=(const OwnRequests &) = delete;
  OwnRequests(OwnRequests &&) = delete;
  OwnRequests &operator=(OwnRequests &&) = delete;
  // Waits until each request is answered, which the end of the connection does
  // too.
  ~OwnRequests() override = default;

  // Has the kernel send a request to the queue of `cpu`, and does not wait for
  // it. When it comes, it is answered at once. EINVAL when this process may not
  // run on `cpu`, and EAGAIN at a limit on threads. The kernel sends none, and
  // nothing says so, for a process that may not use the mount (allow_other in
  // mount.fuse(8)).
  absl::Status Ask(int cpu) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  // Answers a request of our own, and has the server answer any other.
  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> Serve(
      RingSlot &slot) override ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  [[clang::coro_wrapper]] co::Co<absl::Status> Forget(
      std::span<const dcfs::ForgetOne> forgets) override {
    return server_.Forget(forgets);
  }

 private:
  // A thread that waits for one call, which a process of its own makes
  // (ustat_in_own_process), so that a kill of this one ends the connection. The
  // call lasts until its request has a slot.
  struct Caller {
    // That process, which the kernel names in the request, while it calls.
    std::atomic<pid_t> process = 0;
    bool ended = false;
    // Last: it uses the members above.
    std::optional<bedrock::Thread> thread;
  };

  // What the thread of `caller` does.
  void Call(Caller &caller) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  bool IsOurs(const fuse_in_header &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  RequestServer &server_;
  const dev_t mount_;
  absl::Mutex mutex_;
  // Last: its threads use the members above. Those that have ended go with the
  // next Ask.
  std::list<Caller> callers_ ABSL_GUARDED_BY(mutex_);
};

}  // namespace fusewire

#endif  // FUSEWIRE_OWN_REQUESTS_H_
