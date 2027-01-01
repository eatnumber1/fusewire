// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the slots_*.txt prove of a ring's thread: that it loses no slot, and
// that it gives the kernel one only with the reply made (slot_answered.cc says
// what RingSlot does then). Who takes a slot from a list has the right `slot`
// to it, which who lists it or has it fetched uses, and each list has only
// slots of one kind (IsListedRight). Both are of one thread: another takes
// slots only by the lists of CpuShare, under the queue's lock.
//
// The classes are those of ring_server.cc alone, so this has it whole.
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

#include "absl/base/nullability.h"
#include "fusewire/ring_server.cc"  // NOLINT(bugprone-suspicious-include)
#include "fusewire/ring_slot.h"
#include "fusewire/shared_list.h"

namespace fusewire {
namespace {

using Lane = RingServer::Lane;
using Part = Lane::Part;

bool Waits(const SharedSlot &slot) {
  return static_cast<const Served &>(slot).slot_.unanswered_;
}

}  // namespace

// The names that the slots_*.txt have.
extern "C" {
// The thread that a claim is of, and where its started requests are.
extern const OfThread *absl_nonnull const the_thread;
extern const SharedList *absl_nonnull const the_waiting;

// These have no body. Somebody has the slot, and is done with it.
void slot_is_held(const SharedSlot *absl_nonnull slot);
void slot_is_kept(const SharedSlot *absl_nonnull slot);
// The same of what a Served has for the kernel.
void ring_slot_is_held(const RingSlot *absl_nonnull slot);
// Any status that is an error may be at `place` then.
void an_end_is_put(absl::Status *absl_nonnull place);

bool GivesWhatWasListed(const SharedList *absl_nonnull list,
                        const SharedSlot *absl_nullable slot);
bool GivesAStartedOne(const SharedList *absl_nonnull list,
                      const SharedSlot *absl_nullable slot,
                      const SharedList *absl_nonnull waited);
bool TakesTheReply(const RingSlot *absl_nonnull slot, bool is_taken,
                   const Served *absl_nonnull served);
bool IsStillHeld(const Served *absl_nonnull slot, bool is_answered);
bool StillWaits(const Served *absl_nonnull slot, bool is_answered);
bool IsServedByTheThread(const Served *absl_nullable served);
bool IsThePart(const Part *absl_nullable part);
bool IsALane(const Lane *absl_nullable lane);

bool IsAnAnsweredSlot(const Served *absl_nullable served,
                      const OfThread *absl_nullable by);
bool IsASlotWithARequest(const Served *absl_nullable served);
bool IsASlotThatEnded(const Served *absl_nullable served);
bool IsAnEnd(const absl::Status *absl_nonnull place);

bool AnAnsweredSlotIsListedOrFetched(Served *absl_nonnull served);
bool AFetchGoesToTheKernelOnce(Served *absl_nonnull served,
                               OfThread *absl_nonnull by);
bool ARequestThatComesIsListedOnce(Served *absl_nonnull served);
bool ASlotThatEndedIsListedNowhere(Served *absl_nonnull served);
bool EachReplyOfAThreadIsSent(Part *absl_nonnull part);
bool EachStartedRequestIsListedAgainOrAnswered(Lane *absl_nonnull lane);
}

// What a member function has to be given. The prover finds an argument by its
// name, and that of the object is `this`, so each is a member function too.
struct Given {
  // Of SharedList::Add. That a list gives only what was added to it, and that
  // nobody changes `unanswered_` of a slot in a list, is owed.
  bool IsListedRight(const SharedSlot &slot) const;
  // Of Served::Answer and Served::Fetch.
  bool IsToBeAnswered() const;
  bool HasItsReply() const;
  // Of RingSlot::Fetch.
  bool IsAnswered() const;
};

namespace {

// Whether there may be a T at `place`, which is not where the names above are.
template <typename T>
bool IsAnObject(const T *absl_nullable place) {
  auto at = std::bit_cast<uintptr_t>(place);
  auto is_apart = [at](const void *absl_nonnull name) {
    auto other = std::bit_cast<uintptr_t>(name);
    return at + sizeof(T) <= other || other + sizeof(name) <= at;
  };
  return at != 0 && at % alignof(T) == 0 && at <= UINTPTR_MAX - sizeof(T) &&
         is_apart(static_cast<const void *>(&the_thread)) &&
         is_apart(static_cast<const void *>(&the_waiting));
}

// Whether the_thread is an object that is apart from `other`, which is one.
template <typename T>
bool IsApartFromTheThread(const T &other) {
  auto at = std::bit_cast<uintptr_t>(&other);
  auto thread = std::bit_cast<uintptr_t>(the_thread);
  return IsAnObject(the_thread) &&
         (at + sizeof(other) <= thread || thread + sizeof(OfThread) <= at);
}

// Whether `served` has the kernel's buffers, and is a slot of the_thread.
bool IsWhole(const Served &served) {
  return IsAnObject(served.slot_.buffers_.get()) &&
         served.of_.load(std::memory_order_relaxed) == the_thread &&
         IsApartFromTheThread(served);
}

}  // namespace

bool Given::IsListedRight(const SharedSlot &slot) const {
  const auto *list = reinterpret_cast<const SharedList *>(this);
  if (list == &the_thread->answered) return !Waits(slot);
  return (list == &the_thread->arrived || list == &the_thread->in_pages ||
          list == the_waiting) &&
         Waits(slot);
}
bool Given::IsToBeAnswered() const {
  return Waits(*reinterpret_cast<const Served *>(this));
}
bool Given::HasItsReply() const {
  return !Waits(*reinterpret_cast<const Served *>(this));
}

bool Given::IsAnswered() const {
  return !reinterpret_cast<const RingSlot *>(this)->unanswered_;
}

bool GivesWhatWasListed(const SharedList *absl_nonnull list,
                        const SharedSlot *absl_nullable slot) {
  return slot == nullptr || (IsAnObject(static_cast<const Served *>(slot)) &&
                             (list == &the_thread->answered) != Waits(*slot));
}

// `waited` is the variable of AnswerEnded, with all that was in the_waiting.
bool GivesAStartedOne(const SharedList *absl_nonnull list,
                      const SharedSlot *absl_nullable slot,
                      const SharedList *absl_nonnull waited) {
  return slot == nullptr || (IsAnObject(static_cast<const Served *>(slot)) &&
                             (list != waited || Waits(*slot)));
}

// As slot_replies.txt proves of it: true once the reply is made, and then the
// request waits no more. It changes no other slot, and not whose this is.
bool TakesTheReply(const RingSlot *absl_nonnull /*slot*/, bool is_taken,
                   const Served *absl_nonnull served) {
  return Waits(*served) != is_taken && IsWhole(*served);
}

// Of Served::Answer, as slots_answered.txt proves.
bool IsStillHeld(const Served *absl_nonnull /*slot*/, bool is_answered) {
  return !is_answered;
}
bool StillWaits(const Served *absl_nonnull slot, bool is_answered) {
  return is_answered || Waits(*slot);
}

bool IsServedByTheThread(const Served *absl_nullable served) {
  return IsAnObject(served) && Waits(*served) && IsWhole(*served);
}
bool AnAnsweredSlotIsListedOrFetched(Served *absl_nonnull served) {
  slot_is_held(served);
  if (served->Answer()) return true;
  slot_is_kept(served);
  return Waits(*served);
}

bool IsAnAnsweredSlot(const Served *absl_nullable served,
                      const OfThread *absl_nullable by) {
  return IsAnObject(served) && by == the_thread && !Waits(*served) &&
         IsApartFromTheThread(*served) && IsAnObject(&the_thread->io);
}
bool AFetchGoesToTheKernelOnce(Served *absl_nonnull served,
                               OfThread *absl_nonnull by) {
  ring_slot_is_held(&served->slot_);
  served->Fetch(*by);
  return true;
}

// As slot_fetched.txt proves of it, the request waits if there is one.
bool IsASlotWithARequest(const Served *absl_nullable served) {
  return IsAnObject(served) && Waits(*served) && IsWhole(*served) &&
         IsApartFromTheThread(*served->slot_.buffers_) &&
         &served->arrivals_.served_ == served;
}
bool ARequestThatComesIsListedOnce(Served *absl_nonnull served) {
  slot_is_held(served);
  absl::Status status;
  served->arrivals_.Fetched(served->slot_, status);
  return true;
}

bool IsASlotThatEnded(const Served *absl_nullable served) {
  return IsAnObject(served) && !Waits(*served) && IsWhole(*served) &&
         &served->arrivals_.served_ == served && IsAnObject(&the_thread->ends);
}
bool IsAnEnd(const absl::Status *absl_nonnull place) { return !place->ok(); }
bool ASlotThatEndedIsListedNowhere(Served *absl_nonnull served) {
  // It has the place, and begins and ends nothing there.
  union Place {
    Place() {}
    ~Place() {}
    absl::Status status;
  } end;
  an_end_is_put(&end.status);
  slot_is_held(served);
  served->arrivals_.Fetched(served->slot_, end.status);
  slot_is_kept(served);
  return true;
}

bool IsThePart(const Part *absl_nullable part) {
  return IsAnObject(part) && &part->mine == the_thread;
}
bool EachReplyOfAThreadIsSent(Part *absl_nonnull part) {
  Lane::SendReplies(*part);
  return true;
}

bool IsALane(const Lane *absl_nullable lane) {
  // The threads of a lane are in its `parts_`, which is not in the lane.
  return IsAnObject(lane) && &lane->waiting_ == the_waiting &&
         IsApartFromTheThread(*lane);
}
bool EachStartedRequestIsListedAgainOrAnswered(Lane *absl_nonnull lane) {
  lane->AnswerEnded();
  return true;
}

}  // namespace fusewire
