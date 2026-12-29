// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_LOOPBACK_CLOSER_H_
#define EXAMPLES_LOOPBACK_CLOSER_H_

#include <list>
#include <memory>
#include <optional>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"

namespace loopback {

// clang needs it for the `!mutex_` of an annotation.
using co::operator!;

// Closes descriptors on another thread, one after the other. The last close of
// a deleted file frees its blocks, which can take long, and the threads of a
// ring must not wait. Any thread may call it.
class Closer {
 public:
  // The thread has the caller's signal mask.
  static absl::StatusOr<absl_nonnull std::unique_ptr<Closer>> Create();
  Closer(const Closer &) = delete;
  Closer &operator=(const Closer &) = delete;
  Closer(Closer &&) = delete;
  Closer &operator=(Closer &&) = delete;
  // Waits until all are closed.
  ~Closer() = default;

  // For a caller that is about to sleep, as a thread of a ring is: the close is
  // made on its CPU, if it can be.
  void Close(bedrock::FileDescriptor fd) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

 private:
  explicit Closer(absl_nonnull std::unique_ptr<bedrock::BlockingPool> pool)
      : pool_(std::move(pool)) {}

  // What the pool calls. It ends when nothing waits.
  void CloseAll() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Those that wait. None says that the call ends.
  std::list<bedrock::FileDescriptor> Next()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  absl::Mutex mutex_;
  std::list<bedrock::FileDescriptor> waiting_ ABSL_GUARDED_BY(mutex_);
  // Whether the pool has a CloseAll that has yet to look at waiting_.
  bool closes_ ABSL_GUARDED_BY(mutex_) = false;
  // That of CloseAll. Who sets closes_ has it to itself.
  std::optional<co::PoolWork> work_;
  // Last: its call uses the members above until it is destroyed.
  const absl_nonnull std::unique_ptr<bedrock::BlockingPool> pool_;
};

}  // namespace loopback

#endif  // EXAMPLES_LOOPBACK_CLOSER_H_
