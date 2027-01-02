// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What slots_answered.txt, slots_noop.txt, slots_held.txt and slots_waited.txt
// prove: a slot with a request stays with its thread until its reply, and then
// goes on, once (thread_slots.h).
#include <linux/fuse.h>

#include <cstddef>

#include "absl/base/nullability.h"
#include "absl/synchronization/mutex.h"
#include "fusewire/cpu_share.h"
#include "fusewire/reply_proof/proof_only/thread_slots.h"
#include "fusewire/ring_slot.h"
#include "fusewire/shared_list.h"

namespace fusewire {

// The names that those files have.
extern "C" {
// Whether Take was called, and whether Hold was: 0 or 1. Nobody else writes
// them.
extern unsigned char taken;
extern unsigned char has_held;
// The first slot of the list that is taken apart, before.
// NOLINTNEXTLINE(readability-identifier-naming): as in thread_slots.h.
extern const SharedSlot *absl_nullable const the_first;

bool GivesAStartedOne(const SharedList *absl_nonnull list,
                      const SharedSlot *absl_nullable slot,
                      const SharedList *absl_nonnull waited);
bool TakesTheReply(const RingSlot *absl_nonnull slot, bool is_taken,
                   const Served *absl_nonnull served);
bool IsServedByTheThread(const Served *absl_nullable served);
bool AnAnsweredSlotIsListedOrFetched(Served *absl_nonnull served);
bool TakesTheNoOp(const RingSlot *absl_nonnull slot, bool is_taken);
bool IsASlotThatWaits(const Served *absl_nullable served);
bool ANoOpIsAnsweredOrStillWaits(Served *absl_nonnull served);
bool IsAPartOfAQueue(const Part *absl_nullable part);
bool LocksThePart(const absl::MutexLock *absl_nonnull lock,
                  const absl::Mutex *absl_nonnull mutex,
                  const Part *absl_nullable part);
bool GivesToThePart(const SharedList *absl_nonnull list,
                    const SharedSlot *absl_nullable slot,
                    const Part *absl_nullable part,
                    const SharedList *absl_nonnull arrived, size_t held);
bool AddsToThePart(const SharedList *absl_nonnull list,
                   const SharedSlot *absl_nonnull slot,
                   const Part *absl_nullable part, size_t held);
bool HoldsOfThePart(const CpuShare *absl_nonnull share,
                    const SharedSlot *absl_nonnull slot,
                    const Part *absl_nullable part);
bool AnswersOfThePart(const Served *absl_nonnull slot, bool is_answered,
                      const Part *absl_nullable part, size_t held);
bool HoldsNoMore(const Part *absl_nullable part, size_t held, size_t most,
                 const SharedList *absl_nonnull arrived);
bool EachArrivedSlotIsHeldOrListedAgain(Part *absl_nonnull part, size_t most);
bool IsALaneBefore(const Lane *absl_nullable lane);
bool HasOneListOfThem(const Lane *absl_nullable lane,
                      const SharedList *absl_nonnull waited);
bool TakesAStartedOne(const SharedList *absl_nonnull list,
                      const SharedSlot *absl_nullable slot,
                      const SharedList *absl_nonnull waited);
bool AnswersOneTaken(const Served *absl_nonnull slot, bool is_answered);
bool AddsOneTaken(const SharedList *absl_nonnull list,
                  const SharedSlot *absl_nonnull slot);
bool EachStartedRequestIsListedAgainOrAnswered(Lane *absl_nonnull lane);
}

namespace {

// `held` is the variable of HoldNoOps.
bool IsGoingOn(const Part *absl_nullable part, size_t held) {
  return IsAPartOfAQueue(part) && taken == 1 && has_held == (held != 0 ? 1 : 0);
}

// Before the first slot is taken, all are in the list that the function has of
// its own: one in two lists would be had twice, and one in none would be lost.
bool IsNotBegun(const SharedList &old, const SharedList &own) {
  return taken == 0 && old.empty() && own.first_ == the_first;
}

// Whether `served` is a slot of the_thread.
bool IsWhole(const Served &served) {
  return IsOfTheThread(served) && IsApartFromTheThread(served);
}

}  // namespace

bool Given::IsANoOpThatWaits() const {
  const auto *slot = reinterpret_cast<const RingSlot *>(this);
  return slot->unanswered_ && slot->header_.opcode == FUSE_NOTIFY_REPLY;
}

// The prover finds the object of a member by `this`, so these are members too.
// NOLINTBEGIN(readability-convert-member-functions-to-static): as said above.
bool Given::IsCountedAsAnswered() const {
  return the_thread->started == the_started - 1 && IsNobodys(*the_slot) &&
         the_in_pages == 0;
}

bool Given::IsCountedAsSent() const {
  return the_thread->started == the_started - 1 && the_thread->sent &&
         the_in_pages != 0;
}

bool Given::IsANoOpWithItsReply(const SharedSlot &noop) const {
  return !Waits(noop);
}
// NOLINTEND(readability-convert-member-functions-to-static)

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
  return Waits(*served) != is_taken && IsWhole(*served) &&
         the_thread->started == the_started;
}

bool IsServedByTheThread(const Served *absl_nullable served) {
  return IsAnObject(served) && Waits(*served) && IsWhole(*served) &&
         IsTheSlot(served);
}

bool AnAnsweredSlotIsListedOrFetched(Served *absl_nonnull served) {
  slot_is_held(served);
  if (served->Answer()) return true;
  slot_is_kept(served);
  return Waits(*served);
}

// As slot_replies.txt proves of TakeReply for a no-op that waits.
bool TakesTheNoOp(const RingSlot *absl_nonnull slot, bool is_taken) {
  return is_taken && !slot->unanswered_;
}

bool IsASlotThatWaits(const Served *absl_nullable served) {
  return IsAnObject(served) && Waits(*served);
}

bool ANoOpIsAnsweredOrStillWaits(Served *absl_nonnull served) {
  bool is_no_op = served->slot_.header_.opcode == FUSE_NOTIFY_REPLY;
  bool is_answered = served->AnswerNoOp();
  return is_answered == is_no_op && Waits(*served) != is_answered;
}

// Nothing changes `queue` of a part, which is a reference, so this is so after
// each of the calls below too.
bool IsAPartOfAQueue(const Part *absl_nullable part) {
  return IsAnObject(part) && &part->mine == the_thread &&
         IsAnObject(&part->queue);
}

bool LocksThePart(const absl::MutexLock *absl_nonnull /*lock*/,
                  const absl::Mutex *absl_nonnull /*mutex*/,
                  const Part *absl_nullable part) {
  return IsAPartOfAQueue(part) && IsLow(taken) && IsLow(has_held) &&
         IsLow(the_first) && taken == 0 && has_held == 0 &&
         part->mine.arrived.first_ == the_first;
}

// `arrived` is the variable of HoldNoOps, with all that had come.
bool GivesToThePart(const SharedList *absl_nonnull list,
                    const SharedSlot *absl_nullable slot,
                    const Part *absl_nullable part,
                    const SharedList *absl_nonnull arrived, size_t held) {
  return GivesAStartedOne(list, slot, arrived) && IsGoingOn(part, held);
}

bool AddsToThePart(const SharedList *absl_nonnull /*list*/,
                   const SharedSlot *absl_nonnull /*slot*/,
                   const Part *absl_nullable part, size_t held) {
  return IsGoingOn(part, held);
}

bool HoldsOfThePart(const CpuShare *absl_nonnull /*share*/,
                    const SharedSlot *absl_nonnull /*slot*/,
                    const Part *absl_nullable part) {
  return IsAPartOfAQueue(part) && taken == 1 && has_held == 1;
}

// As slots_noop.txt proves.
bool AnswersOfThePart(const Served *absl_nonnull slot, bool is_answered,
                      const Part *absl_nullable part, size_t held) {
  return Waits(*slot) != is_answered && IsGoingOn(part, held);
}

bool HoldsNoMore(const Part *absl_nullable part, size_t held, size_t most,
                 const SharedList *absl_nonnull arrived) {
  return IsAPartOfAQueue(part) && IsLow(taken) && IsLow(has_held) &&
         IsLow(the_first) && held <= most && has_held == (held != 0 ? 1 : 0) &&
         (taken == 1 || IsNotBegun(part->mine.arrived, *arrived));
}

bool EachArrivedSlotIsHeldOrListedAgain(Part *absl_nonnull part, size_t most) {
  return Lane::HoldNoOps(*part, most) <= most;
}

bool IsALaneBefore(const Lane *absl_nullable lane) {
  return IsALane(lane) && IsLow(taken) && IsLow(the_first) && taken == 0 &&
         lane->waiting_.first_ == the_first;
}

// `waited` is the variable of AnswerEnded.
bool HasOneListOfThem(const Lane *absl_nullable lane,
                      const SharedList *absl_nonnull waited) {
  return IsALane(lane) && IsLow(taken) && IsLow(the_first) &&
         (taken == 1 || IsNotBegun(lane->waiting_, *waited));
}

bool TakesAStartedOne(const SharedList *absl_nonnull list,
                      const SharedSlot *absl_nullable slot,
                      const SharedList *absl_nonnull waited) {
  return GivesAStartedOne(list, slot, waited) && taken == 1;
}

bool AnswersOneTaken(const Served *absl_nonnull slot, bool is_answered) {
  return StillWaits(slot, is_answered) && taken == 1;
}

bool AddsOneTaken(const SharedList *absl_nonnull /*list*/,
                  const SharedSlot *absl_nonnull /*slot*/) {
  return taken == 1;
}

bool EachStartedRequestIsListedAgainOrAnswered(Lane *absl_nonnull lane) {
  lane->AnswerEnded();
  return true;
}

}  // namespace fusewire
