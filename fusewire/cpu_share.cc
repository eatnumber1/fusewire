// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/cpu_share.h"

#include <bit>
#include <cstddef>
#include <optional>
#include <utility>

#include "absl/base/nullability.h"
#include "fusewire/shared_list.h"

namespace fusewire {

void CpuShare::SetRuns(size_t t) {
  runs_ |= Bit(t);
  waits_ &= ~Bit(t);
}

void CpuShare::SetWaits(size_t t) {
  runs_ &= ~Bit(t);
  waits_ |= Bit(t);
}

void CpuShare::SetCalls(size_t t) {
  runs_ &= ~Bit(t);
  waits_ &= ~Bit(t);
}

void CpuShare::SetOpen(size_t t, size_t open) {
  open_ = (open_ & ~Bit(t)) | (open > 0 ? Bit(t) : 0);
}

bool CpuShare::Run(size_t t) {
  SetRuns(t);
  return std::exchange(unread_, false);
}

SharedSlot *absl_nullable CpuShare::Claim(size_t t, SharedList &arrived,
                                          SharedList &answered) {
  arrived_.Append(arrived);
  answered_.Append(answered);
  SharedSlot *claimed = arrived_.Take();
  if (claimed != nullptr) open_ |= Bit(t);
  return claimed;
}

bool CpuShare::MayCall(size_t t, size_t started) const {
  return started == 0 && ((runs_ | waits_) & ~Bit(t)) != 0;
}

bool CpuShare::OtherHasOpen(size_t t) const {
  return (open_ & (runs_ | waits_) & ~Bit(t)) != 0;
}

CpuShare::Given CpuShare::Give(size_t t, Mine mine) {
  bool another_runs = AnotherRuns(t);
  Threads sleepers = waits_ & ~Bit(t);
  // The order of the cases is the model's. A `t` that is refused runs on.
  SetRuns(t);
  // The pool: a request could still come to `t`, or it is the last one that is
  // out of a call.
  if (mine.has_free_slot || (!another_runs && sleepers == 0)) return {};
  bool none_of_mine = mine.arrived.empty() && mine.answered.empty();
  // A slot comes with each of these, but none with a message.
  bool left = !arrived_.empty() || !answered_.empty();
  bool reading = unread_ || mine.woken_to_read;
  bool others = OtherHasOpen(t);
  // Nothing is given, and nobody has to look.
  if (none_of_mine && others && !left && !reading) {
    SetOpen(t, mine.open);
    SetCalls(t);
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
  SetOpen(t, mine.open);
  unread_ = unread_ || mine.woken_to_read;
  SetCalls(t);
  // A thread that runs looks at the list before it waits.
  if (another_runs) return {.call = true, .wake = std::nullopt};
  // None runs, and one is out of a call: it waits.
  auto sleeper = static_cast<size_t>(std::bit_width(sleepers) - 1);
  SetRuns(sleeper);
  return {.call = true, .wake = sleeper};
}

void CpuShare::Back(size_t t) { SetRuns(t); }

void CpuShare::Hold(SharedSlot &noop) { held_.Add(noop); }

std::optional<CpuShare::Ended> CpuShare::End(size_t t, SharedList &answered,
                                             size_t started, size_t open) {
  if (!arrived_.empty()) return std::nullopt;
  bool replies = !answered.empty() || !answered_.empty();
  // Each reply is left once at most: with messages that keep coming, two
  // threads might leave them to each other for ever.
  bool left = replies && AnotherRuns(t) && started == 0 && !passed_;
  passed_ = left;
  if (left) {
    answered_.Append(answered);
  } else {
    answered.Append(answered_);
  }
  SetOpen(t, open > 0 || (!left && replies) ? 1 : 0);
  // With something to read it wakes itself, and so runs still.
  if (unread_) {
    SetRuns(t);
  } else {
    SetWaits(t);
  }
  return Ended{.send = !left, .read_again = unread_, .held = !held_.empty()};
}

void CpuShare::Release(SharedList &answered) {
  SharedSlot *noop = held_.Take();
  if (noop != nullptr) answered.Add(*noop);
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
  if ((runs_ & Bit(t)) != 0) return false;
  SetCalls(t);
  open_ &= ~Bit(t);
  return true;
}

}  // namespace fusewire
