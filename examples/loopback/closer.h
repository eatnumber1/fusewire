// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_LOOPBACK_CLOSER_H_
#define EXAMPLES_LOOPBACK_CLOSER_H_

#include <memory>
#include <optional>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/fd.h"
#include "bedrock/thread.h"
#include "ringwork/inbox.h"

namespace loopback {

// clang needs it for the `!mutex_` of an annotation.
using co::operator!;

// Closes descriptors on a thread of its own. The last close of a deleted file
// frees its blocks, which can take long, and the threads of a ring must not
// wait. Any thread may call it.
class Closer {
 public:
  // The thread has the caller's signal mask.
  static absl::StatusOr<absl_nonnull std::unique_ptr<Closer>> Create();
  Closer(const Closer &) = delete;
  Closer &operator=(const Closer &) = delete;
  Closer(Closer &&) = delete;
  Closer &operator=(Closer &&) = delete;
  // Waits until all are closed.
  ~Closer();

  void Close(bedrock::FileDescriptor fd) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

 private:
  Closer() = default;

  // What the thread does.
  void Run() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Waits for descriptors. None once the end has come and all are closed.
  std::vector<bedrock::FileDescriptor> Next()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  absl::Mutex mutex_;
  std::vector<bedrock::FileDescriptor> waiting_ ABSL_GUARDED_BY(mutex_);
  bool ending_ ABSL_GUARDED_BY(mutex_) = false;
  // Last: it uses the members above until it is joined.
  std::optional<bedrock::Thread> thread_;
};

}  // namespace loopback

#endif  // EXAMPLES_LOOPBACK_CLOSER_H_
