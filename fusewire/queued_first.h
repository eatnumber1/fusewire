// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How a request waits for those that the kernel queued before it
// (RequestServer::AfterQueued).
#ifndef FUSEWIRE_QUEUED_FIRST_H_
#define FUSEWIRE_QUEUED_FIRST_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "ringwork/co.h"
#include "ringwork/event.h"

namespace fusewire {

// Those requests of a ring thread that wait, and for which queues. The thread
// has all queues, and all here is on it. formal/ring_wait.tla is the
// specification: the thread sends a mark, which comes back after all that had a
// slot before it. A queue then has nothing older if a slot that was committed
// is in the kernel. For any other queue there are more marks.
//
// This only keeps count. It sends no mark, and asks for no slot.
class QueuedFirst {
 public:
  QueuedFirst() = default;
  QueuedFirst(const QueuedFirst &) = delete;
  QueuedFirst &operator=(const QueuedFirst &) = delete;
  QueuedFirst(QueuedFirst &&) = delete;
  QueuedFirst &operator=(QueuedFirst &&) = delete;
  // Nothing waits by now.
  ~QueuedFirst() = default;

  // Waits until Serve was called of each request from before, but for those
  // that wait here. An error means that this one was cancelled first.
  co::Co<absl::Status> Wait();

  // A request whose coroutine has started, and that waits for something else
  // before its Serve is called. Those that wait here go on after that.
  class Coming {
   public:
    explicit Coming(QueuedFirst &all);
    Coming(const Coming &) = delete;
    Coming &operator=(const Coming &) = delete;
    Coming(Coming &&) = delete;
    Coming &operator=(Coming &&) = delete;
    // Its Serve is called before the thread is in its ring again.
    ~Coming();

   private:
    friend class QueuedFirst;
    QueuedFirst &all_;
    const uint64_t number_;
    Coming *absl_nullable previous_;
    Coming *absl_nullable next_ = nullptr;
  };

  // Whether a request waits.
  bool any() const { return !waiters_.empty(); }
  // Whether another mark would tell something. `shown` says of a queue whether
  // a slot that was committed is not back.
  bool WantsMark(absl::FunctionRef<bool(size_t queue)> shown) const;
  // One is on its way, for all that wait now.
  void MarkSent();
  // It is back, and nothing was committed since the thread was in its ring.
  // Calls `hidden` for each queue that may still have something older.
  void MarkIsBack(size_t queues, absl::FunctionRef<bool(size_t queue)> shown,
                  absl::FunctionRef<void(size_t queue)> hidden);
  // Nothing can show whether `queue` has something older. So nobody waits for
  // it any more.
  void GiveUp(size_t queue);
  // Has those go on that wait for no queue any more. After the coroutine of
  // each request that has come was started.
  void LetGo();

 private:
  struct Waiter {
    // Whether the mark that is on its way was sent after this came.
    bool marked = false;
    // The queues that it waits for. Before the first mark is back: all.
    std::optional<std::vector<size_t>> queues;
    // Once that is none: those Coming with a lower number are older.
    std::optional<uint64_t> older_than;
    co::Event go;
  };

  // Has `waiter` go on, if nothing that is Coming is older.
  void LetGoUnlessComing(Waiter &waiter) const;

  // The longest waiting first.
  std::vector<Waiter *absl_nonnull> waiters_;
  // The oldest and the newest.
  Coming *absl_nullable first_coming_ = nullptr;
  Coming *absl_nullable last_coming_ = nullptr;
  uint64_t next_number_ = 0;
};

}  // namespace fusewire

#endif  // FUSEWIRE_QUEUED_FIRST_H_
