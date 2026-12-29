// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/loopback/closer.h"

#include <list>
#include <memory>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/memory/memory.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"

namespace loopback {

absl::StatusOr<absl_nonnull std::unique_ptr<Closer>> Closer::Create() {
  ASSIGN_OR_RETURN(absl_nonnull std::unique_ptr<bedrock::BlockingPool> pool,
                   bedrock::BlockingPool::Create("closer"));
  return absl::WrapUnique(new Closer(std::move(pool)));
}

void Closer::Close(bedrock::FileDescriptor fd) {
  {
    absl::MutexLock lock(mutex_);
    waiting_.push_back(std::move(fd));
    if (std::exchange(closes_, true)) return;
  }
  // The call before has begun, and so is done with `work_`.
  pool_->SubmitNear(work_.emplace([this] { CloseAll(); }).work);
}

void Closer::CloseAll() {
  while (!Next().empty()) {
  }
}

std::list<bedrock::FileDescriptor> Closer::Next() {
  absl::MutexLock lock(mutex_);
  closes_ = !waiting_.empty();
  return std::exchange(waiting_, {});
}

}  // namespace loopback
