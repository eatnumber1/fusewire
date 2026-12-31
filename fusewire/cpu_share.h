// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the ring threads of one CPU share (DESIGN.md, "Calls that block").
// formal/cpu_ring.tla is the specification: each method is a step of it, or a
// part of one, and says which.
#ifndef FUSEWIRE_CPU_SHARE_H_
#define FUSEWIRE_CPU_SHARE_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "fusewire/shared_list.h"

namespace fusewire {

// The lists of a CPU's ring threads, and what each of them says to the others:
// that it runs, waits or calls, and whether it has a slot that a request can
// still come to or wait in. It only keeps data and decides. It makes no system
// call, wakes nobody, allocates nothing and has no lock: its user holds the
// CPU's lock around each call.
//
// Below, `t` is the thread that calls, less than the number of threads. Where
// a count of slots is taken, only whether it is 0 matters, as in the model.
class CpuShare {
 public:
  // chosen: the most that the prototype of stealing was measured with.
  static constexpr size_t kMostThreads = 8;

  // Init. `threads` is from 1 to kMostThreads. All wait and have no slot.
  explicit CpuShare(size_t threads) : threads_(threads) {}
  CpuShare(const CpuShare &) = delete;
  CpuShare &operator=(const CpuShare &) = delete;
  CpuShare(CpuShare &&) = delete;
  CpuShare &operator=(CpuShare &&) = delete;
  ~CpuShare() = default;

  // Init: `t` has the first slots, `open` of them.
  void SetOpen(size_t t, size_t open);

  // Mark: `t` begins a turn, and runs. Whether somebody left the reading of the
  // device to it, which it now has taken.
  bool Run(size_t t);

  // Claim, for a `t` that runs. Puts `arrived`, those of `t` that have not
  // started, and `answered`, its replies, on the CPU's lists, and takes the
  // oldest that has not started. It is then a slot of `t`. Null if there is
  // none: End is next.
  SharedSlot *absl_nullable Claim(size_t t, SharedList &arrived,
                                  SharedList &answered);

  // Begin: whether `t` may make a call itself. It may if it has `started`
  // none, and another thread is in no call. If not, the pool makes the call.
  bool MayCall(size_t t, size_t started) const;

  // What Give decided.
  struct Given {
    // Whether `t` makes the call itself. If not, the pool does, and `t` runs
    // on.
    bool call = false;
    // The thread that the user wakes, after it lets go of the lock.
    std::optional<size_t> wake;
  };
  // What Give takes of `t`.
  struct Mine {
    // Those that have not started, and the replies. A `t` that gives them, to
    // any thread, gets them back empty.
    SharedList &arrived;
    SharedList &answered;
    // Whether `t` has a slot that is empty, or a no-op that it has yet to take.
    bool has_free_slot;
    // How many slots `t` has, those of `arrived` and `answered` not counted.
    size_t open;
    // Whether its poll of the device has fired.
    bool woken_to_read;
  };
  // Give, for a `t` that runs, after it has filled its slots. A `call` with
  // `woken_to_read` leaves the reading to whoever runs next.
  Given Give(size_t t, Mine mine);

  // Back: the call of `t` has returned.
  void Back(size_t t);

  // Keeps a no-op that a thread got while it filled its slots (Take's `hold`).
  void Hold(SharedSlot &noop);

  // What End decided.
  struct Ended {
    // `answered` now has all replies, also the others', and `t` sends them. If
    // not, they are all on the CPU's list, for a thread that runs.
    bool send = false;
    // `t` wakes itself once it has sent, to read the device.
    bool read_again = false;
  };
  // End, for a `t` that runs and has claimed all of its own. `answered` has the
  // replies of `t`, `started` counts its requests that have started and are
  // not answered, and `open` its slots but for those and those of `answered`.
  // Nullopt, and nothing changed, if a request is on the list: claim again.
  std::optional<Ended> End(size_t t, SharedList &answered, size_t started,
                           size_t open);

  // What NeedsSlot decided.
  enum class More : uint8_t {
    kNo,    // It needs none.
    kHeld,  // A held no-op is added to `answered`: answering it frees a slot.
    kNew,   // The user makes a new slot: there is no no-op.
  };
  // NeedsSlot in Commit, for a `t` that runs or waits: whether it needs one
  // slot more. It does if each of its `slots` is one of its `started` requests,
  // it has some, and no other thread outside a call has one.
  More NeedsSlot(size_t t, size_t slots, size_t started, SharedList &answered);

  // Stop: `t` waits, after the end, and has nothing that has started. False if
  // somebody woke it for the list: then it takes one more turn.
  bool Stop(size_t t);

  // For an interrupt: calls `hit` for each request on the list.
  void ForEachArrived(absl::FunctionRef<void(SharedSlot &)> hit) const;

 private:
  friend struct CpuSharePeer;  // The proofs put it into any state.

  // As the model's `state`.
  enum class State : uint8_t { kRuns, kWaits, kCalls };

  // What the other threads do.
  struct Others {
    // Whether one runs.
    bool run = false;
    // One that waits.
    std::optional<size_t> sleeper;
  };
  Others OthersOf(size_t t) const;

  // Whether a thread other than `t` that is in no call has a slot: the model's
  // `others`, and what NeedsSlot asks.
  bool OtherHasOpen(size_t t) const;

  const size_t threads_;
  std::array<State, kMostThreads> state_ = {
      State::kWaits, State::kWaits, State::kWaits, State::kWaits,
      State::kWaits, State::kWaits, State::kWaits, State::kWaits};
  // As the model's `open`, of which only whether it is 0 is asked.
  std::array<bool, kMostThreads> open_ = {};
  SharedList arrived_;
  SharedList answered_;
  SharedList held_;
  // On the list: that somebody has to read the device.
  bool unread_ = false;
  // Whether replies on the list were left there for another to send.
  bool passed_ = false;
};

}  // namespace fusewire

#endif  // FUSEWIRE_CPU_SHARE_H_
