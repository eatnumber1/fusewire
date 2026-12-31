// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/cpu_share.h"

#include <cstddef>
#include <optional>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "fusewire/shared_list.h"

namespace fusewire {

void CpuShare::SetOpen(size_t t, size_t open) { open_[t] = open > 0; }

bool CpuShare::Run(size_t t) {
  state_[t] = State::kRuns;
  return std::exchange(unread_, false);
}

SharedSlot *absl_nullable CpuShare::Claim(size_t t, SharedList &arrived,
                                          SharedList &answered) {
  arrived_.Append(arrived);
  answered_.Append(answered);
  SharedSlot *claimed = arrived_.Take();
  if (claimed != nullptr) open_[t] = true;
  return claimed;
}

bool CpuShare::MayCall(size_t t, size_t started) const {
  if (started != 0) return false;
  for (size_t o = 0; o < threads_; ++o) {
    if (o != t && state_[o] != State::kCalls) return true;
  }
  return false;
}

CpuShare::Others CpuShare::OthersOf(size_t t) const {
  Others others;
  for (size_t o = 0; o < threads_; ++o) {
    if (o == t) continue;
    if (state_[o] == State::kRuns) others.run = true;
    if (state_[o] == State::kWaits) others.sleeper = o;
  }
  return others;
}

bool CpuShare::OtherHasOpen(size_t t) const {
  for (size_t o = 0; o < threads_; ++o) {
    if (o != t && state_[o] != State::kCalls && open_[o]) return true;
  }
  return false;
}

CpuShare::Given CpuShare::Give(size_t t, Mine mine) {
  auto [another_runs, sleeper] = OthersOf(t);
  // The order of the cases is the model's. A `t` that is refused runs on.
  state_[t] = State::kRuns;
  // The pool: a request could still come to `t`, or it is the last one that is
  // out of a call.
  if (mine.has_free_slot || (!another_runs && !sleeper.has_value())) return {};
  bool none_of_mine = mine.arrived.empty() && mine.answered.empty();
  // A slot comes with each of these, but none with a message.
  bool left = !arrived_.empty() || !answered_.empty();
  bool reading = unread_ || mine.woken_to_read;
  bool others = OtherHasOpen(t);
  // Nothing is given, and nobody has to look.
  if (none_of_mine && others && !left && !reading) {
    open_[t] = mine.open > 0;
    state_[t] = State::kCalls;
    return {.call = true, .wake = std::nullopt};
  }
  if (none_of_mine && !left && !others) {
    // Nobody else has a slot, so a no-op is answered to make one. Without a
    // no-op the pool makes the call.
    SharedSlot *noop = held_.Take();
    if (noop == nullptr) return {};
    answered_.Add(*noop);
  }
  arrived_.Append(mine.arrived);
  answered_.Append(mine.answered);
  open_[t] = mine.open > 0;
  unread_ = unread_ || mine.woken_to_read;
  state_[t] = State::kCalls;
  // A thread that runs looks at the list before it waits.
  if (another_runs) return {.call = true, .wake = std::nullopt};
  // None runs, and one is out of a call: it waits.
  state_[*sleeper] = State::kRuns;
  return {.call = true, .wake = sleeper};
}

void CpuShare::Back(size_t t) { state_[t] = State::kRuns; }

void CpuShare::Hold(SharedSlot &noop) { held_.Add(noop); }

std::optional<CpuShare::Ended> CpuShare::End(size_t t, SharedList &answered,
                                             size_t started, size_t open) {
  if (!arrived_.empty()) return std::nullopt;
  bool replies = !answered.empty() || !answered_.empty();
  // Each reply is left once at most: with messages that keep coming, two
  // threads might leave them to each other for ever.
  bool left = replies && OthersOf(t).run && started == 0 && !passed_;
  passed_ = left;
  if (left) {
    answered_.Append(answered);
  } else {
    answered.Append(answered_);
  }
  open_[t] = open > 0 || (!left && replies);
  // With something to read it wakes itself, and so runs still.
  state_[t] = unread_ ? State::kRuns : State::kWaits;
  return Ended{.send = !left, .read_again = unread_};
}

CpuShare::More CpuShare::NeedsSlot(size_t t, size_t slots, size_t started,
                                   SharedList &answered) {
  if (started == 0 || slots != started || OtherHasOpen(t)) return More::kNo;
  SharedSlot *noop = held_.Take();
  if (noop == nullptr) return More::kNew;
  answered.Add(*noop);
  return More::kHeld;
}

bool CpuShare::Stop(size_t t) {
  if (state_[t] == State::kRuns) return false;
  state_[t] = State::kCalls;
  open_[t] = false;
  return true;
}

void CpuShare::ForEachArrived(absl::FunctionRef<void(SharedSlot &)> hit) const {
  for (SharedSlot *slot = arrived_.first_; slot != nullptr; slot = slot->next) {
    hit(*slot);
  }
}

}  // namespace fusewire
