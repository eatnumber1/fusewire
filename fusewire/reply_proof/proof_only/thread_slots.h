// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the slots_*.txt prove of a ring's thread: that it loses no slot, and
// that it gives the kernel one only with the reply made (slot_answered.cc says
// what RingSlot does then). Who takes a slot from a list has the right `slot`
// to it, which who lists it or has it fetched uses, and each list has only
// slots of one kind (IsListedRight). Both are of one thread: another takes
// slots only by the lists of CpuShare, under the queue's lock.
//
// The classes are those of ring_server.cc alone, so this has it whole. Each
// .cc that includes this is a program of its own.
#ifndef FUSEWIRE_REPLY_PROOF_PROOF_ONLY_THREAD_SLOTS_H_
#define FUSEWIRE_REPLY_PROOF_PROOF_ONLY_THREAD_SLOTS_H_

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
// NOLINTNEXTLINE(bugprone-suspicious-include): its classes are of it alone.
#include "fusewire/ring_server.cc"
#include "fusewire/ring_slot.h"
#include "fusewire/shared_list.h"

namespace fusewire {

using Lane = RingServer::Lane;
using Part = Lane::Part;
using Queue = RingServer::Queue;

// The names that the slots_*.txt have.
extern "C" {
// NOLINTBEGIN(readability-identifier-naming): the variables of the claims,
// which have no value here.
// The thread that a claim is of, and where its started requests are.
extern const OfThread *absl_nonnull const the_thread;
extern const SharedList *absl_nonnull const the_waiting;
// The slot, and what the thread counts before.
extern const Served *absl_nonnull const the_slot;
extern const size_t the_fetching;
extern const size_t the_started;
// What SlotRequest::pages says of it: whether its data is in pages, 0 or 1.
extern const unsigned char the_in_pages;
// NOLINTEND(readability-identifier-naming)

// These have no body. Somebody has the slot, and is done with it.
void slot_is_held(const SharedSlot *absl_nonnull slot);
void slot_is_kept(const SharedSlot *absl_nonnull slot);
}

// What a member function has to be given. The prover finds an argument by its
// name, and that of the object is `this`, so each is a member function too.
struct Given {
  // Of SharedList::Add. Owed, as a claim of SharedList's own: Take gives only
  // what Add or Append has put there. Owed, as RingSlot's own: nobody changes
  // `unanswered_` of a slot in a list.
  bool IsListedRight(const SharedSlot &slot) const;
  // Of Served::Answer and Served::Fetch.
  bool IsToBeAnswered() const;
  bool HasItsReply() const;
  // The same of Served::Answer.
  bool IsCountedAsAnswered() const;
  bool IsCountedAsSent() const;
  // Of CpuShare::Hold.
  bool IsANoOpWithItsReply(const SharedSlot &noop) const;
  // Of RingSlot::TakeReply, where nobody has called Start.
  bool IsANoOpThatWaits() const;
  // Of RingSlot::Fetch and RingSlot::Interrupt.
  bool IsAnswered() const;
  // Of what Arrivals::Fetched and Served::Fetch call last: whose the slot is
  // then, and what its thread counts.
  bool IsCountedAsCome() const;
  bool IsListedByItsPages() const;
  bool IsCountedAsEnded() const;
  bool IsCountedAsFetched() const;
  // Of Served::Start.
  bool IsInterruptedIfDue() const;
  bool WaitsForItsReply() const;
  // Of DeviceReader::ReadNext.
  bool IsLeftToRead() const;
  // Of both that make a Served, of Served::Fetch, and of CpuShare::SetOpen.
  bool IsOfTheQueueWithMemory(const bedrock::FileDescriptor &device,
                              uint16_t queue, size_t payload_size) const;
  bool IsOfTheQueueWithPool(const bedrock::FileDescriptor &device,
                            uint16_t queue, const PayloadPool &pool,
                            uint16_t place) const;
  // OfThread is of ring_server.cc alone, so no member here can name it.
  bool IsForTheThread(const std::byte &by) const;
  bool IsToldWhatIsOpen(size_t open) const;
};

// Whether `name` is below kNamesEnd. The names are no part of the program, so
// they may be anywhere: here they are below all that it has.
constexpr uintptr_t kNamesEnd = 4096;
template <typename Name>
inline bool IsLow(const Name &name) {
  // NOLINTNEXTLINE(bugprone-sizeof-expression): a name may be a pointer.
  return std::bit_cast<uintptr_t>(&name) <= kNamesEnd - sizeof(name);
}

// Whether there may be a T at `place`, which is not where the names are.
template <typename T>
inline bool IsAnObject(const T *absl_nullable place) {
  auto at = std::bit_cast<uintptr_t>(place);
  return at >= kNamesEnd && at % alignof(T) == 0 &&
         at <= UINTPTR_MAX - sizeof(T) && IsLow(the_thread) &&
         IsLow(the_waiting);
}

inline bool Waits(const SharedSlot &slot) {
  return static_cast<const Served &>(slot).slot_.unanswered_;
}

// Whether `served` is the slot whose thread has the counts.
inline bool IsTheSlot(const Served *absl_nullable served) {
  return served == the_slot && IsLow(the_slot) && IsLow(the_fetching) &&
         IsLow(the_started) && IsLow(the_in_pages);
}

// Whether the_thread is an object that is apart from `other`, which is one.
template <typename T>
inline bool IsApartFromTheThread(const T &other) {
  auto at = std::bit_cast<uintptr_t>(&other);
  auto thread = std::bit_cast<uintptr_t>(the_thread);
  return IsAnObject(the_thread) &&
         (at + sizeof(other) <= thread || thread + sizeof(OfThread) <= at);
}

inline bool IsOfTheThread(const Served &served) {
  return served.of_.load(std::memory_order_relaxed) == the_thread;
}

inline bool IsNobodys(const Served &served) {
  return served.of_.load(std::memory_order_relaxed) == nullptr;
}

// Whether `interrupted` is an optional: that it has a value is a byte of 0
// or 1.
inline bool HasAnOptional(const Served &served) {
  struct Parts {
    uint64_t value;
    unsigned char has_value;
  };
  static_assert(sizeof(Parts) == sizeof(served.interrupted));
  return reinterpret_cast<const Parts *>(&served.interrupted)->has_value <= 1;
}

[[gnu::used]] inline bool Given::IsListedRight(const SharedSlot &slot) const {
  const auto *list = reinterpret_cast<const SharedList *>(this);
  if (list == &the_thread->answered) return !Waits(slot);
  return (list == &the_thread->arrived || list == &the_thread->in_pages ||
          list == the_waiting) &&
         Waits(slot);
}

[[gnu::used]] inline bool Given::IsToBeAnswered() const {
  return Waits(*reinterpret_cast<const Served *>(this));
}

[[gnu::used]] inline bool Given::HasItsReply() const {
  return !Waits(*reinterpret_cast<const Served *>(this));
}

extern "C" [[gnu::used]] inline bool SaysOfThePages(
    const std::optional<co::syscalls::RegisteredBuffer> *absl_nonnull returned,
    const SlotRequest *absl_nonnull /*slot*/) {
  struct Parts {
    co::syscalls::RegisteredBuffer value;
    unsigned char has_value = 0;
  };
  static_assert(sizeof(Parts) == sizeof(*returned));
  unsigned char is_in_pages =
      reinterpret_cast<const Parts *>(returned)->has_value;
  return is_in_pages == the_in_pages && is_in_pages <= 1;
}

// Of Served::Answer, as slots_answered.txt proves.
extern "C" [[gnu::used]] inline bool IsStillHeld(
    const Served *absl_nonnull /*slot*/, bool is_answered) {
  return !is_answered;
}

extern "C" [[gnu::used]] inline bool StillWaits(const Served *absl_nonnull slot,
                                                bool is_answered) {
  return is_answered || Waits(*slot);
}

extern "C" [[gnu::used]] inline bool IsALane(const Lane *absl_nullable lane) {
  // The threads of a lane are in its `parts_`, which is not in the lane.
  return IsAnObject(lane) && &lane->waiting_ == the_waiting &&
         IsApartFromTheThread(*lane);
}

[[gnu::used]] inline bool Given::IsAnswered() const {
  return !reinterpret_cast<const RingSlot *>(this)->unanswered_;
}

extern "C" [[gnu::used]] inline bool GivesWhatWasListed(
    const SharedList *absl_nonnull list, const SharedSlot *absl_nullable slot) {
  return slot == nullptr || (IsAnObject(static_cast<const Served *>(slot)) &&
                             (list == &the_thread->answered) != Waits(*slot) &&
                             HasAnOptional(static_cast<const Served &>(*slot)));
}

}  // namespace fusewire

#endif  // FUSEWIRE_REPLY_PROOF_PROOF_ONLY_THREAD_SLOTS_H_
