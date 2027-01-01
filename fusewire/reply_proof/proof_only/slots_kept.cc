// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the slots_*.txt prove of a ring's thread: that it loses no slot, and
// that it gives the kernel one only with the reply made (slot_answered.cc says
// what RingSlot does then). Who takes a slot from a list has the right `slot`
// to it, which who lists it or has it fetched uses, and each list has only
// slots of one kind (IsListedRight). Both are of one thread: another takes
// slots only by the lists of CpuShare, under the queue's lock.
//
// The classes are those of ring_server.cc alone, so this has it whole.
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

bool IsAtAMultiple(const void *absl_nullable place, size_t of) {
  return place != nullptr && std::bit_cast<uintptr_t>(place) % of == 0;
}

bool Waits(const SharedSlot &slot) {
  return static_cast<const Served &>(slot).slot_.unanswered_;
}

extern "C" {
// The thread that a claim is of, and where its started requests are.
extern const OfThread *absl_nonnull const the_thread;
extern const SharedList *absl_nonnull const the_waiting;

// These have no body. Somebody has the slot, and is done with it.
void slot_is_held(const SharedSlot *absl_nonnull slot);
void slot_is_kept(const SharedSlot *absl_nonnull slot);

// Of SharedList::Add and Take. That a list gives only what was added, and that
// nobody changes `unanswered_` of a slot in a list, is owed.
bool IsOfTheThread(const Served *absl_nonnull served) {
  return served->of_.load(std::memory_order_relaxed) == the_thread;
}
bool IsListedRight(const SharedList *absl_nonnull list,
                   const SharedSlot *absl_nonnull slot) {
  if (list == &the_thread->answered) return !Waits(*slot);
  return (list == &the_thread->arrived || list == &the_thread->in_pages ||
          list == the_waiting) &&
         Waits(*slot);
}
bool GivesWhatWasListed(const SharedList *absl_nonnull list,
                        const SharedSlot *absl_nullable slot) {
  return slot == nullptr || (IsAtAMultiple(slot, alignof(Served)) &&
                             (list == &the_thread->answered) != Waits(*slot));
}

// As slot_replies.txt proves of it: true once the reply is made, and then the
// request waits no more. It changes no other slot, and not whose this is.
bool TakesTheReply(const RingSlot *absl_nonnull /*slot*/, bool is_taken,
                   const Served *absl_nonnull served) {
  return Waits(*served) != is_taken && IsOfTheThread(served);
}
bool IsFree(const RingSlot *absl_nonnull slot) { return !slot->unanswered_; }

// What Answer and Fetch of a Served do, of which each has a claim here.
bool IsStillHeld(const Served *absl_nonnull /*slot*/, bool is_answered) {
  return !is_answered;
}
bool StillWaits(const Served *absl_nonnull slot, bool is_answered) {
  return is_answered || Waits(*slot);
}
bool IsToBeAnswered(const Served *absl_nonnull slot) { return Waits(*slot); }
bool HasItsReply(const Served *absl_nonnull slot) { return !Waits(*slot); }

bool IsServedByTheThread(const Served *absl_nullable served) {
  return IsAtAMultiple(served, alignof(Served)) &&
         IsAtAMultiple(the_thread, alignof(OfThread)) && Waits(*served) &&
         IsOfTheThread(served);
}
bool AnAnsweredSlotIsListedOrFetched(Served *absl_nonnull served) {
  slot_is_held(served);
  if (!served->Answer()) slot_is_kept(served);
  return true;
}

bool IsThePart(const Part *absl_nullable part) {
  return IsAtAMultiple(part, alignof(Part)) && &part->mine == the_thread;
}
bool EachReplyOfAThreadIsSent(Part *absl_nonnull part) {
  Lane::SendReplies(*part);
  return true;
}

bool IsALane(const Lane *absl_nullable lane) {
  return IsAtAMultiple(lane, alignof(Lane)) && &lane->waiting_ == the_waiting;
}
bool EachStartedRequestIsListedAgainOrAnswered(Lane *absl_nonnull lane) {
  lane->AnswerEnded();
  return true;
}
}

}  // namespace
}  // namespace fusewire
