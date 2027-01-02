// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/queued_first.h"

#include <cstddef>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "ringwork/co.h"
#include "ringwork/event.h"

namespace fusewire {

co::Co<absl::Status> QueuedFirst::Wait() {
  Waiter waiter;
  waiters_.push_back(&waiter);
  absl::Status waited = co_await waiter.go.Wait();
  std::erase(waiters_, &waiter);
  co_return waited;
}

QueuedFirst::Coming::Coming(QueuedFirst &all)
    : all_(all), number_(all.next_number_++), previous_(all.last_coming_) {
  (previous_ != nullptr ? previous_->next_ : all_.first_coming_) = this;
  all_.last_coming_ = this;
}

QueuedFirst::Coming::~Coming() {
  (previous_ != nullptr ? previous_->next_ : all_.first_coming_) = next_;
  (next_ != nullptr ? next_->previous_ : all_.last_coming_) = previous_;
  for (Waiter *waiter : all_.waiters_) {
    if (waiter->older_than.has_value()) all_.LetGoUnlessComing(*waiter);
  }
}

bool QueuedFirst::WantsMark(
    absl::FunctionRef<bool(size_t queue)> shown) const {
  return absl::c_any_of(waiters_, [&](const Waiter *absl_nonnull waiter) {
    return !waiter->queues.has_value() ||
           absl::c_any_of(*waiter->queues, shown);
  });
}

void QueuedFirst::MarkSent() {
  for (Waiter *waiter : waiters_) waiter->marked = true;
}

void QueuedFirst::MarkIsBack(size_t queues,
                             absl::FunctionRef<bool(size_t queue)> shown,
                             absl::FunctionRef<void(size_t queue)> hidden) {
  for (Waiter *waiter : waiters_) {
    if (!std::exchange(waiter->marked, false)) continue;
    std::vector<size_t> left;
    auto look = [&](size_t queue) {
      if (shown(queue)) return;
      left.push_back(queue);
      hidden(queue);
    };
    if (waiter->queues.has_value()) {
      for (size_t queue : *waiter->queues) look(queue);
    } else {
      for (size_t queue = 0; queue < queues; ++queue) look(queue);
    }
    waiter->queues = std::move(left);
  }
}

void QueuedFirst::GiveUp(size_t queue) {
  for (Waiter *waiter : waiters_) {
    if (waiter->queues.has_value()) std::erase(*waiter->queues, queue);
  }
}

void QueuedFirst::LetGo() {
  for (Waiter *waiter : waiters_) {
    if (waiter->older_than.has_value() || !waiter->queues.has_value() ||
        !waiter->queues->empty()) {
      continue;
    }
    waiter->older_than = next_number_;
    LetGoUnlessComing(*waiter);
  }
}

void QueuedFirst::LetGoUnlessComing(Waiter &waiter) const {
  if (first_coming_ == nullptr ||
      first_coming_->number_ >= *waiter.older_than) {
    waiter.go.Set();
  }
}

}  // namespace fusewire
