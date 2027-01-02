// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What slots_fetched.txt, slots_arrived.txt, slots_ended.txt and slots_sent.txt
// prove: a slot goes to the kernel with its reply, and comes back to one list,
// or has ended (thread_slots.h).
#include <cstddef>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "fusewire/reply_proof/proof_only/thread_slots.h"
#include "fusewire/ring_slot.h"
#include "fusewire/shared_list.h"

namespace fusewire {

// The names that those files have.
extern "C" {
// The same of what a Served has for the kernel.
void ring_slot_is_held(const RingSlot *absl_nonnull slot);
// Any status that is an error may be at `place` then.
void an_end_is_put(absl::Status *absl_nonnull place);

bool IsAnAnsweredSlot(const Served *absl_nullable served,
                      const OfThread *absl_nullable by);
bool AFetchGoesToTheKernelOnce(Served *absl_nonnull served,
                               OfThread *absl_nonnull by);
bool IsASlotWithARequest(const Served *absl_nullable served);
bool HasARequestInPages(const Served *absl_nullable served);
bool HasACopiedRequest(const Served *absl_nullable served);
bool ARequestInPagesIsListedOnce(Served *absl_nonnull served);
bool ACopiedRequestIsListedOnce(Served *absl_nonnull served);
bool IsASlotThatEnded(const Served *absl_nullable served);
bool IsAnEnd(const absl::Status *absl_nonnull place);
bool ASlotThatEndedIsListedNowhere(Served *absl_nonnull served);
bool IsThePart(const Part *absl_nullable part);
bool EachReplyOfAThreadIsSent(Part *absl_nonnull part);
}

// Another thread's ring does not have the pages (OfThread::in_pages).
bool Given::IsListedByItsPages() const {
  const auto *list = reinterpret_cast<const SharedList *>(this);
  if (the_in_pages != 0) return list == &the_thread->in_pages;
  return list == &the_thread->arrived;
}

// The prover finds the object of a member by `this`, so these are members too.
// NOLINTBEGIN(readability-convert-member-functions-to-static): as said above.
bool Given::IsCountedAsCome() const {
  return Waits(*the_slot) && the_thread->fetching == the_fetching - 1 &&
         IsOfTheThread(*the_slot);
}

bool Given::IsCountedAsEnded() const {
  return the_thread->fetching == the_fetching - 1 && IsNobodys(*the_slot);
}

bool Given::IsCountedAsFetched() const {
  return the_thread->fetching == the_fetching + 1 && IsOfTheThread(*the_slot);
}
// NOLINTEND(readability-convert-member-functions-to-static)

bool IsAnAnsweredSlot(const Served *absl_nullable served,
                      const OfThread *absl_nullable by) {
  return IsAnObject(served) && by == the_thread && !Waits(*served) &&
         IsTheSlot(served) && the_thread->fetching == the_fetching &&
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
  return IsAnObject(served) && Waits(*served) && IsOfTheThread(*served) &&
         IsTheSlot(served) && the_thread->fetching == the_fetching &&
         IsApartFromTheThread(*served) && &served->arrivals_.served_ == served;
}

bool HasARequestInPages(const Served *absl_nullable served) {
  return IsASlotWithARequest(served) && the_in_pages == 1;
}

bool HasACopiedRequest(const Served *absl_nullable served) {
  return IsASlotWithARequest(served) && the_in_pages == 0;
}

bool ARequestInPagesIsListedOnce(Served *absl_nonnull served) {
  slot_is_held(served);
  absl::Status status = absl::OkStatus();
  served->arrivals_.Fetched(served->slot_, status);
  return true;
}

bool ACopiedRequestIsListedOnce(Served *absl_nonnull served) {
  slot_is_held(served);
  absl::Status status = absl::OkStatus();
  served->arrivals_.Fetched(served->slot_, status);
  return true;
}

bool IsASlotThatEnded(const Served *absl_nullable served) {
  return IsAnObject(served) && !Waits(*served) && IsOfTheThread(*served) &&
         IsTheSlot(served) && the_thread->fetching == the_fetching &&
         IsApartFromTheThread(*served) &&
         &served->arrivals_.served_ == served && IsAnObject(&the_thread->ends);
}

bool IsAnEnd(const absl::Status *absl_nonnull place) { return !place->ok(); }

bool ASlotThatEndedIsListedNowhere(Served *absl_nonnull served) {
  // It has the place, and begins and ends nothing there.
  union Place {
    Place() {}
    Place(const Place &) = delete;
    Place &operator=(const Place &) = delete;
    Place(Place &&) = delete;
    Place &operator=(Place &&) = delete;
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

}  // namespace fusewire
