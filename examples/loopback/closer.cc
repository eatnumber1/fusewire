// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/loopback/closer.h"

#include <memory>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/memory/memory.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/fd.h"
#include "bedrock/thread.h"

namespace loopback {

absl::StatusOr<absl_nonnull std::unique_ptr<Closer>> Closer::Create() {
  auto closer = absl::WrapUnique(new Closer());
  ASSIGN_OR_RETURN(
      bedrock::Thread thread,
      bedrock::Thread::Start({.name = "closer"},
                             [self = closer.get()] { self->Run(); }));
  closer->thread_.emplace(std::move(thread));
  return closer;
}

Closer::~Closer() {
  absl::MutexLock lock(mutex_);
  ending_ = true;
}

void Closer::Close(bedrock::FileDescriptor fd) {
  absl::MutexLock lock(mutex_);
  waiting_.push_back(std::move(fd));
}

void Closer::Run() {
  while (!Next().empty()) {
  }
}

std::vector<bedrock::FileDescriptor> Closer::Next() {
  absl::MutexLock lock(mutex_);
  auto due = [this]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
    return ending_ || !waiting_.empty();
  };
  mutex_.Await(absl::Condition(&due));
  return std::exchange(waiting_, {});
}

}  // namespace loopback
