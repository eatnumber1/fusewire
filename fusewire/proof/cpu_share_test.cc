// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What each step of fusewire/cpu_share.h does, as formal/cpu_ring.tla has it,
// from every state with up to 3 threads and 2 elements in each list, or 1 for
// Give, which takes crux too long otherwise. Each proof says the whole state
// after its step, so no element is lost or in two lists. But for Walk the lists
// are proof_only/shared_list_stand_in.cc, which shared_list_test.cc is proved
// of too.
//
// Of the model's invariants, GivenIsSeen: if something is on the lists, some
// thread runs. And OneIsFree: some thread is in no call. Stop says that a
// thread calls which has stopped, and the model does not count it.
#include "fusewire/cpu_share.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "absl/functional/function_ref.h"
#include "bedrock/proof/proved_test.h"
#include "fusewire/proof/shared_slots.h"
#include "fusewire/shared_list.h"
#include "gtest/gtest.h"

namespace fusewire {

// Writes and reads what a CpuShare keeps. The states are 0 for runs, 1 for
// waits and 2 for calls.
struct CpuSharePeer {
  static void Set(CpuShare &share, size_t t, uint32_t state, bool open) {
    share.state_[t] = static_cast<CpuShare::State>(state);
    share.open_[t] = open;
  }
  static uint32_t State(const CpuShare &share, size_t t) {
    return static_cast<uint32_t>(share.state_[t]);
  }
  static bool Open(const CpuShare &share, size_t t) { return share.open_[t]; }
  static SharedList &Arrived(CpuShare &share) { return share.arrived_; }
  static SharedList &Answered(CpuShare &share) { return share.answered_; }
  static SharedList &Held(CpuShare &share) { return share.held_; }
  static bool &Unread(CpuShare &share) { return share.unread_; }
  static bool &Passed(CpuShare &share) { return share.passed_; }
};

namespace {

using ::bedrock::Any32UpTo;
using ::bedrock::Either;
using Peer = CpuSharePeer;

constexpr uint32_t kRuns = 0;
constexpr uint32_t kWaits = 1;
constexpr uint32_t kCalls = 2;
constexpr uint32_t kStates = 3;
constexpr size_t kThreads = 3;
// The most of a choice: a state and whether it has a slot, a number of threads
// and one of them, and the states of two threads.
constexpr uint32_t kMostOfAThread = 5;
constexpr uint32_t kMostThreadsAndT = 5;
constexpr uint32_t kMostStates = 8;
// The flags: two of the class, and then what a step is given.
constexpr uint32_t kUnread = 0;
constexpr uint32_t kPassed = 1;
constexpr uint32_t kHasFree = 2;
constexpr uint32_t kWoken = 3;
constexpr uint32_t kGiveOpen = 4;
constexpr uint32_t kStarted = 2;
constexpr uint32_t kEndOpen = 3;
// The most that the flags can be, by how many there are.
constexpr uint32_t kTwoFlags = 3;
constexpr uint32_t kFourFlags = 15;
constexpr uint32_t kFiveFlags = 31;

// Some elements in a row: `n` from nodes[from] on.
struct Row {
  size_t from = 0;
  size_t n = 0;
};

// What a list has: these rows, one after the other.
using Rows = std::array<Row, 2>;

struct Thread {
  uint32_t state = kWaits;
  bool open = false;
};

// Each list has its own nodes, and the no-op of Hold one more.
constexpr size_t kArrived = 0;
constexpr size_t kAnswered = 2;
constexpr size_t kHeld = 4;
constexpr size_t kMineArrived = 6;
constexpr size_t kMineAnswered = 8;
constexpr size_t kNoop = 10;
static_assert(kNoop < kSharedSlots);

// What a state is, to compare one with another.
struct State {
  std::array<Thread, kThreads> threads;
  Rows arrived, answered, held, mine_arrived, mine_answered;
  bool unread = false;
  bool passed = false;
};

// The flag `i` of `flags`.
bool Bit(uint32_t flags, uint32_t i) { return ((flags >> i) & 1) != 0; }

size_t Count(const Rows &rows) { return rows[0].n + rows[1].n; }

// `rows` without their first element, which there is.
Rows Rest(Rows rows) {
  Row &row = rows[0].n != 0 ? rows[0] : rows[1];
  ++row.from;
  --row.n;
  return rows;
}

size_t First(const Rows &rows) {
  return rows[0].n != 0 ? rows[0].from : rows[1].from;
}

// How long each list is (Fill), up to one element in each, or two. It is one
// choice, so that gtest's few values reach each case.
constexpr uint32_t kLists = 5;
constexpr uint32_t kHeldBit = 0;
constexpr uint32_t kMineAnsweredBit = 1;
constexpr uint32_t kArrivedBit = 2;
constexpr uint32_t kAnsweredBit = 3;
constexpr uint32_t kMineArrivedBit = 4;
constexpr uint32_t kOne = 31;
constexpr uint32_t kTwo = 1023;
uint32_t Lengths(uint32_t most) { return Any32UpTo("lengths", most); }

// A CpuShare in any state, and the lists of one of its threads, `t`.
struct World {
  explicit World(size_t threads_in, size_t t_in)
      : threads(threads_in), t(t_in), share(threads_in) {}

  // `lengths` has for the list `i` whether it has any, and 5 bits higher
  // whether it has two.
  static void Fill(SharedList &list, Rows &rows, size_t from, uint32_t lengths,
                   uint32_t i) {
    size_t second = Bit(lengths, kLists + i) ? 1 : 0;
    size_t n = Bit(lengths, i) ? 1 + second : 0;
    rows = {Row{.from = from, .n = n}, Row{}};
    for (size_t k = 0; k < n; ++k) list.Add(g_shared_slots[from + k]);
  }

  // Any state, with `lengths` for the lists. `flags` has unread and passed in
  // its lowest bits.
  void Choose(uint32_t flags, uint32_t lengths) {
    for (size_t o = 0; o < threads; ++o) {
      uint32_t both = Any32UpTo("a thread", kMostOfAThread);
      before.threads[o] = {.state = both % kStates, .open = both >= kStates};
      Put(o);
    }
    before.unread = Peer::Unread(share) = Bit(flags, kUnread);
    before.passed = Peer::Passed(share) = Bit(flags, kPassed);
    Fill(Peer::Held(share), before.held, kHeld, lengths, kHeldBit);
    Fill(mine_answered, before.mine_answered, kMineAnswered, lengths,
         kMineAnsweredBit);
    Fill(Peer::Arrived(share), before.arrived, kArrived, lengths, kArrivedBit);
    Fill(Peer::Answered(share), before.answered, kAnswered, lengths,
         kAnsweredBit);
    Fill(mine_arrived, before.mine_arrived, kMineArrived, lengths,
         kMineArrivedBit);
  }

  void Put(size_t o) {
    Peer::Set(share, o, before.threads[o].state, before.threads[o].open);
  }

  // Each other thread gets a state, a digit of `states` to the base kStates.
  void SetOthers(uint32_t states) {
    for (size_t o = 0; o < threads; ++o) {
      if (o == t) continue;
      before.threads[o].state = states % kStates;
      Put(o);
      states /= kStates;
    }
  }

  // The model has `t` in this state when it takes the step.
  void Of(uint32_t state) {
    before.threads[t].state = state;
    Put(t);
  }

  // Whether a thread other than `t` was in this state.
  bool Another(uint32_t state) const {
    bool found = false;
    for (size_t o = 0; o < threads; ++o) {
      if (o != t && before.threads[o].state == state) found = true;
    }
    return found;
  }

  // The model's `others`.
  bool Others() const {
    bool found = false;
    for (size_t o = 0; o < threads; ++o) {
      if (o != t && before.threads[o].state != kCalls &&
          before.threads[o].open) {
        found = true;
      }
    }
    return found;
  }

  static bool Has(SharedList list, const Rows &rows) {
    for (const Row &row : rows) {
      for (size_t i = 0; i < row.n; ++i) {
        if (list.Take() != &g_shared_slots[row.from + i]) return false;
      }
    }
    return list.Take() == nullptr;
  }

  // All is as `want` says.
  void Is(const State &want) {
    for (size_t o = 0; o < threads; ++o) {
      EXPECT_EQ(Peer::State(share, o), want.threads[o].state);
      EXPECT_EQ(Peer::Open(share, o), want.threads[o].open);
    }
    EXPECT_EQ(Peer::Unread(share), want.unread);
    EXPECT_EQ(Peer::Passed(share), want.passed);
    EXPECT_TRUE(Has(Peer::Arrived(share), want.arrived));
    EXPECT_TRUE(Has(Peer::Answered(share), want.answered));
    EXPECT_TRUE(Has(Peer::Held(share), want.held));
    EXPECT_TRUE(Has(mine_arrived, want.mine_arrived));
    EXPECT_TRUE(Has(mine_answered, want.mine_answered));
  }

  bool OneIsFree() const {
    bool found = false;
    for (size_t o = 0; o < threads; ++o) {
      if (Peer::State(share, o) != kCalls) found = true;
    }
    return found;
  }

  bool GivenIsSeen() {
    if (Peer::Arrived(share).empty() && Peer::Answered(share).empty() &&
        !Peer::Unread(share)) {
      return true;
    }
    bool runs = false;
    for (size_t o = 0; o < threads; ++o) {
      if (Peer::State(share, o) == kRuns) runs = true;
    }
    return runs;
  }

  const size_t threads;
  const size_t t;
  CpuShare share;
  SharedList mine_arrived;
  SharedList mine_answered;
  State before;
};

// Runs `step` for one of the numbers of threads and one of the threads. They
// are constants to crux, whose checks are then small enough for its memory.
void ForAThread(absl::FunctionRef<void(size_t threads, size_t t)> step) {
  uint32_t chosen = Any32UpTo("threads and t", kMostThreadsAndT);
  uint32_t at = 0;
  for (size_t threads = 1; threads <= kThreads; ++threads) {
    for (size_t t = 0; t < threads; ++t, ++at) {
      if (at == chosen) step(threads, t);
    }
  }
}

// Whether it is called with the slots from the first on.
struct InOrder {
  void operator()(SharedSlot &slot) {
    if (&slot != &g_shared_slots[hits]) in_order = false;
    ++hits;
  }
  size_t hits = 0;
  bool in_order = true;
};

// The walk of an interrupt follows the links, so this has the real list.
PROVED_TEST(CpuShareProof, Walk) {
  CpuShare share(1);
  size_t count = Any32UpTo("count", 2);
  for (size_t i = 0; i < count; ++i) {
    Peer::Arrived(share).Add(g_shared_slots[i]);
  }
  SOMETIMES(count == 2);
  InOrder seen;
  share.ForEachArrived(seen);
  EXPECT_TRUE(seen.in_order);
  EXPECT_EQ(seen.hits, count);
}

// What Give has to decide.
struct Decided {
  bool pool = false;
  // It calls, and gives nothing.
  bool silent = false;
  bool gives = false;
  // It gives a no-op, so that another thread has a slot.
  bool lends = false;
  bool wakes = false;
};

Decided GiveDecides(const World &w, bool has_free, bool woken) {
  const State &b = w.before;
  bool another_runs = w.Another(kRuns);
  bool nobody = !another_runs && !w.Another(kWaits);
  bool none_of_mine = Count(b.mine_arrived) == 0 && Count(b.mine_answered) == 0;
  bool left = Count(b.arrived) != 0 || Count(b.answered) != 0;
  bool reading = b.unread || woken;
  bool others = w.Others();
  bool pool = has_free || nobody ||
              (none_of_mine && !others && !left && Count(b.held) == 0);
  bool silent = !pool && none_of_mine && others && !left && !reading;
  bool gives = !pool && !silent;
  return {.pool = pool,
          .silent = silent,
          .gives = gives,
          .lends = gives && none_of_mine && !others && !left,
          .wakes = gives && !another_runs};
}

// The state after it, but for the thread that is woken.
State AfterGive(const World &w, const Decided &decided, bool open, bool woken) {
  const State &b = w.before;
  State want = b;
  want.threads[w.t].state = decided.pool ? kRuns : kCalls;
  if (!decided.pool) want.threads[w.t].open = open;
  if (decided.gives) {
    want.unread = b.unread || woken;
    want.arrived = {b.arrived[0], b.mine_arrived[0]};
    want.answered = {b.answered[0], b.mine_answered[0]};
    want.mine_arrived = {};
    want.mine_answered = {};
  }
  if (decided.lends) {
    want.answered = {Row{.from = First(b.held), .n = 1}, Row{}};
    want.held = Rest(b.held);
  }
  return want;
}

// `states` is SetOthers'.
void GiveFrom(size_t threads, size_t t, uint32_t states) {
  uint32_t flags = Any32UpTo("flags", kFiveFlags);
  World w(threads, t);
  w.Choose(flags, Lengths(kOne));
  w.Of(kRuns);
  w.SetOthers(states);
  bool has_free = Bit(flags, kHasFree);
  bool woken = Bit(flags, kWoken);
  bool open = Bit(flags, kGiveOpen);
  Decided decided = GiveDecides(w, has_free, woken);
  SOMETIMES(decided.pool);
  SOMETIMES(decided.silent);
  SOMETIMES(decided.gives && !decided.wakes);
  SOMETIMES(decided.wakes);
  SOMETIMES(decided.lends);

  CpuShare::Given out = w.share.Give(t, {.arrived = w.mine_arrived,
                                         .answered = w.mine_answered,
                                         .has_free_slot = has_free,
                                         .open = open ? 1U : 0U,
                                         .woken_to_read = woken});

  EXPECT_EQ(out.call, !decided.pool);
  EXPECT_EQ(out.wake.has_value(), decided.wakes);
  // The rest would only take crux longer to find a mistake.
  if (out.call == decided.pool || out.wake.has_value() != decided.wakes) return;
  State want = AfterGive(w, decided, open, woken);
  if (out.wake.has_value()) {
    size_t woke = *out.wake;
    EXPECT_TRUE(woke < threads && woke != t &&
                w.before.threads[woke].state == kWaits);
    if (woke < threads) want.threads[woke].state = kRuns;
  }
  w.Is(want);
  EXPECT_TRUE(w.OneIsFree());
  EXPECT_TRUE(w.GivenIsSeen());
}

// The states are constants to crux too: Give writes to the thread that it
// wakes, and if crux does not know which that is, it loses sight of all that
// the class keeps.
PROVED_TEST(CpuShareProof, Give) {
  ForAThread([](size_t threads, size_t t) {
    uint32_t chosen = Any32UpTo("states", kMostStates);
    uint32_t others = 1;
    for (size_t o = 1; o < threads; ++o) others *= kStates;
    for (uint32_t states = 0; states < others; ++states) {
      if (states == chosen) GiveFrom(threads, t, states);
    }
  });
}

void EndOf(size_t threads, size_t t) {
  uint32_t flags = Any32UpTo("flags", kFourFlags);
  World w(threads, t);
  w.Choose(flags, Lengths(kTwo));
  w.Of(kRuns);
  size_t started = Bit(flags, kStarted) ? 1 : 0;
  bool open = Bit(flags, kEndOpen);

  const State &b = w.before;
  bool request = Count(b.arrived) != 0;
  bool replies = Count(b.answered) != 0 || Count(b.mine_answered) != 0;
  bool left = replies && w.Another(kRuns) && started == 0 && !b.passed;
  SOMETIMES(request);
  SOMETIMES(!request && left);
  SOMETIMES(!request && !left && replies);
  SOMETIMES(!request && b.unread);

  std::optional<CpuShare::Ended> out =
      w.share.End(t, w.mine_answered, started, open ? 1 : 0);

  State want = b;
  EXPECT_EQ(out.has_value(), !request);
  if (out.has_value()) {
    EXPECT_EQ(out->send, !left);
    EXPECT_EQ(out->read_again, b.unread);
    want.passed = left;
    want.threads[t].state = b.unread ? kRuns : kWaits;
    want.threads[t].open = open || (!left && replies);
    if (left) {
      want.answered = {b.answered[0], b.mine_answered[0]};
      want.mine_answered = {};
    } else {
      want.answered = {};
      want.mine_answered = {b.mine_answered[0], b.answered[0]};
    }
  }
  w.Is(want);
  EXPECT_TRUE(w.OneIsFree());
  EXPECT_TRUE(w.GivenIsSeen());
}

PROVED_TEST(CpuShareProof, End) { ForAThread(EndOf); }

// Claim and NeedsSlot, which move elements.
void MovesOf(size_t threads, size_t t) {
  uint32_t flags = Any32UpTo("flags", kTwoFlags);
  World w(threads, t);
  w.Choose(flags, Lengths(kTwo));
  bool claims = Either("claims");
  // Each 0 or 1, as only whether they are equal and 0 matters.
  uint32_t counts = Any32UpTo("counts", kTwoFlags);
  const State &b = w.before;
  State want = b;

  if (claims) {
    w.Of(kRuns);
    want = b;
    Rows all = {b.arrived[0], b.mine_arrived[0]};
    bool some = Count(all) != 0;
    SOMETIMES(some);
    SOMETIMES(!some);
    SharedSlot *claimed = w.share.Claim(t, w.mine_arrived, w.mine_answered);
    EXPECT_EQ(claimed, some ? &g_shared_slots[First(all)] : nullptr);
    want.arrived = some ? Rest(all) : Rows{};
    want.answered = {b.answered[0], b.mine_answered[0]};
    want.mine_arrived = {};
    want.mine_answered = {};
    if (some) want.threads[t].open = true;
  } else {
    size_t slots = counts & 1;
    size_t started = counts >> 1;
    bool needs = started != 0 && slots == started && !w.Others();
    bool noop = Count(b.held) != 0;
    SOMETIMES(!needs);
    SOMETIMES(needs && noop);
    SOMETIMES(needs && !noop);
    CpuShare::More more = w.share.NeedsSlot(t, slots, started, w.mine_answered);
    EXPECT_EQ(more, !needs ? CpuShare::More::kNo
                    : noop ? CpuShare::More::kHeld
                           : CpuShare::More::kNew);
    if (needs && noop) {
      want.mine_answered = {b.mine_answered[0],
                            Row{.from = First(b.held), .n = 1}};
      want.held = Rest(b.held);
    }
  }
  w.Is(want);
}

PROVED_TEST(CpuShareProof, Moves) { ForAThread(MovesOf); }

// The steps, of which the last is any other: SetOpen.
constexpr uint32_t kRun = 0;
constexpr uint32_t kBack = 1;
constexpr uint32_t kHold = 2;
constexpr uint32_t kStop = 3;
constexpr uint32_t kMayCall = 4;
constexpr uint32_t kMostSteps = 5;

// The steps that say what a thread does, and the rest.
void OthersOf(size_t threads, size_t t) {
  uint32_t flags = Any32UpTo("flags", kFourFlags);
  World w(threads, t);
  w.Choose(flags, Lengths(kTwo));
  uint32_t step = Any32UpTo("step", kMostSteps);
  uint32_t count = flags >> 2;
  const State &b = w.before;
  State want = b;
  bool seen = w.GivenIsSeen();
  bool free = w.OneIsFree();

  if (step == kRun) {
    EXPECT_EQ(w.share.Run(t), b.unread);
    want.unread = false;
    want.threads[t].state = kRuns;
  } else if (step == kBack) {
    w.share.Back(t);
    want.threads[t].state = kRuns;
  } else if (step == kHold) {
    w.share.Hold(g_shared_slots[kNoop]);
    want.held = {b.held[0], Row{.from = kNoop, .n = 1}};
  } else if (step == kStop) {
    bool woken = b.threads[t].state == kRuns;
    SOMETIMES(woken);
    SOMETIMES(!woken);
    EXPECT_EQ(w.share.Stop(t), !woken);
    if (!woken) want.threads[t] = {.state = kCalls, .open = false};
  } else if (step == kMayCall) {
    bool may = count == 0 && (w.Another(kRuns) || w.Another(kWaits));
    SOMETIMES(may);
    SOMETIMES(!may);
    EXPECT_EQ(w.share.MayCall(t, count), may);
  } else {
    w.share.SetOpen(t, count);
    want.threads[t].open = count != 0;
  }
  w.Is(want);
  if (seen) EXPECT_TRUE(w.GivenIsSeen());
  if (free && step != kStop) EXPECT_TRUE(w.OneIsFree());
}

PROVED_TEST(CpuShareProof, Others) { ForAThread(OthersOf); }

}  // namespace
}  // namespace fusewire
