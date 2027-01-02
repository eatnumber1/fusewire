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
#include "absl/base/thread_annotations.h"
#include "fusewire/ring_server.cc"  // NOLINT(bugprone-suspicious-include)
#include "fusewire/ring_slot.h"
#include "fusewire/shared_list.h"

namespace fusewire {
namespace {

using Lane = RingServer::Lane;
using Part = Lane::Part;
using Queue = RingServer::Queue;

bool Waits(const SharedSlot &slot) {
  return static_cast<const Served &>(slot).slot_.unanswered_;
}

}  // namespace

// The names that the slots_*.txt have.
extern "C" {
// The thread that a claim is of, and where its started requests are.
extern const OfThread *absl_nonnull const the_thread;
extern const SharedList *absl_nonnull const the_waiting;
// The slot, and what the thread counts before.
extern const Served *absl_nonnull const the_slot;
extern const size_t the_fetching;
extern const size_t the_started;
// What RingSlot::pages says of it: whether its data is in pages, 0 or 1.
extern const unsigned char the_in_pages;
// What a turn meets. Of the slot that it takes next: its request, which one is
// to be interrupted and, as 0 or 1, whether one is, and whether all are. Of its
// end: what End says, and whether a reply was sent or is to be.
extern const uint64_t the_request;
extern const uint64_t the_interrupt;
extern const unsigned char the_interrupt_is_due;
extern const unsigned char the_cancelled;
extern const unsigned char the_held;
extern const unsigned char the_unread;
extern const unsigned char the_replies;
// Whether Run says that the reading of the device was left to it: 0 or 1.
extern const unsigned char the_reading_is_left;
// Whether ReadNext was called since Run: 0 or 1. Nobody else writes it.
extern unsigned char has_read;
// Whether Wake was called since SendReplies: 0 or 1.
extern unsigned char woken;
// Whether Take was called, and whether Hold was: 0 or 1. Nobody else writes
// them.
extern unsigned char taken;
extern unsigned char has_held;
// The first slot of the list that is taken apart, before.
extern const SharedSlot *absl_nullable const the_first;
// What a new slot is to be made of: the device, the number of its queue, its
// pool, which is null if it has none, or else the size of its own memory. Of
// the pool: how many buffers it has, and which is the slot's.
extern const bedrock::FileDescriptor *absl_nonnull const the_device;
extern const uint16_t the_queue_number;
extern const PayloadPool *absl_nullable const the_pool;
extern const size_t the_payload_size;
extern const size_t the_buffers;
extern const size_t the_place;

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
bool SaysOfThePages(
    const std::optional<co::syscalls::RegisteredBuffer> *absl_nonnull returned,
    const RingSlot *absl_nonnull slot);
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
bool HasARequestInPages(const Served *absl_nullable served);
bool HasACopiedRequest(const Served *absl_nullable served);
bool ARequestInPagesIsListedOnce(Served *absl_nonnull served);
bool ACopiedRequestIsListedOnce(Served *absl_nonnull served);
bool ASlotThatEndedIsListedNowhere(Served *absl_nonnull served);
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

bool GivesAClaimedOne(const CpuShare *absl_nonnull share, size_t t,
                      const SharedList *absl_nonnull arrived,
                      const SharedList *absl_nonnull answered,
                      const SharedSlot *absl_nullable slot);
bool SaysWhatIsLeft(const CpuShare *absl_nonnull share, size_t t, bool is_left);
bool IsRead(const DeviceReader *absl_nonnull reader);
bool HasReadIfLeft(const absl::Mutex *absl_nonnull mutex);
bool IsNextToStart(const Queue *absl_nonnull queue,
                   const Part *absl_nonnull part,
                   const SharedSlot *absl_nullable slot);
bool LetsGo(const absl::Mutex *absl_nonnull mutex,
            const Lane *absl_nonnull lane);
bool HasTakenSent(const Part *absl_nonnull part);
bool HasSent(const Part *absl_nonnull part);
bool IsWoken(const Lane *absl_nonnull lane);
bool GivesAnEnd(const CpuShare *absl_nonnull share, size_t t,
                const SharedList *absl_nonnull answered, size_t started,
                size_t open, uint32_t ended);
bool StillWaitsInTheRing(const RingSlot *absl_nonnull slot, uint64_t unique);
bool WaitsForItsServer(const Served *absl_nonnull slot,
                       const OfThread *absl_nonnull by);
bool IsATurn(const Lane *absl_nullable lane, const Part *absl_nullable part);
bool IsThePartOf(const Lane *absl_nullable lane,
                 const Part *absl_nullable part);
bool IsInATurn(const Lane *absl_nullable lane, const Part *absl_nullable part,
               const Queue *absl_nullable queue);
bool EachClaimedSlotIsStartedAndKept(Lane *absl_nonnull lane,
                                     Part *absl_nonnull part);

bool IsAQueueOfThePart(const Queue *absl_nullable queue,
                       const Part *absl_nullable part);
bool IsNext(const Queue *absl_nonnull queue, const Part *absl_nonnull part,
            const SharedSlot *absl_nullable slot);
bool TheNextSlotWaits(Queue *absl_nonnull queue, Part *absl_nonnull part)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(queue->mutex);

bool IsALaneToAddTo(const Lane *absl_nullable lane,
                    const Part *absl_nullable part,
                    const bedrock::FileDescriptor *absl_nullable device,
                    size_t payload_size)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(part->queue.mutex);
bool SaysTheBuffers(const PayloadPool *absl_nonnull pool, size_t buffers);
bool IsNewMemory(size_t size, const void *absl_nullable memory);
bool IsNewWithMemory(const Served *absl_nonnull served,
                     const bedrock::FileDescriptor *absl_nonnull device,
                     uint16_t queue, size_t payload_size);
bool IsNewWithPool(const Served *absl_nonnull served,
                   const bedrock::FileDescriptor *absl_nonnull device,
                   uint16_t queue, const PayloadPool *absl_nonnull pool,
                   uint16_t place);
bool ANewSlotIsFetchedOnce(Lane *absl_nonnull lane, Part *absl_nonnull part,
                           const bedrock::FileDescriptor *absl_nonnull device,
                           size_t payload_size)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(part->queue.mutex);

bool EachReplyOfAThreadIsSent(Part *absl_nonnull part);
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
  // Of what Arrivals::Fetched, Served::Fetch and Served::Answer call last:
  // whose the slot is then, and what its thread counts.
  bool IsCountedAsCome() const;
  bool IsListedByItsPages() const;
  bool IsCountedAsEnded() const;
  bool IsCountedAsFetched() const;
  bool IsCountedAsAnswered() const;
  bool IsCountedAsSent() const;
  // Of Served::Start.
  bool IsInterruptedIfDue() const;
  // Of both that make a Served, of Served::Fetch, and of CpuShare::SetOpen.
  bool IsOfTheQueueWithMemory(const bedrock::FileDescriptor &device,
                              uint16_t queue, size_t payload_size) const;
  bool IsOfTheQueueWithPool(const bedrock::FileDescriptor &device,
                            uint16_t queue, const PayloadPool &pool,
                            uint16_t place) const;
  // OfThread is of ring_server.cc alone, so no member here can name it.
  bool IsForTheThread(const std::byte &by) const;
  bool IsToldWhatIsOpen(size_t open) const;
  // Of DeviceReader::ReadNext.
  bool IsLeftToRead() const;
  // Of CpuShare::Hold.
  bool IsANoOpWithItsReply(const SharedSlot &noop) const;
  // Of RingSlot::Fetch and RingSlot::Interrupt.
  bool IsAnswered() const;
  bool WaitsForItsReply() const;
  // Of RingSlot::TakeReply, where nobody has called Start.
  bool IsANoOpThatWaits() const;
};

namespace {

// Whether `name` is below kNamesEnd. The names are no part of the program, so
// they may be anywhere: here they are below all that it has.
constexpr uintptr_t kNamesEnd = 4096;
template <typename Name>
bool IsLow(const Name &name) {
  return std::bit_cast<uintptr_t>(&name) <= kNamesEnd - sizeof(name);
}

// Whether there may be a T at `place`, which is not where the names are.
template <typename T>
bool IsAnObject(const T *absl_nullable place) {
  auto at = std::bit_cast<uintptr_t>(place);
  return at >= kNamesEnd && at % alignof(T) == 0 &&
         at <= UINTPTR_MAX - sizeof(T) && IsLow(the_thread) &&
         IsLow(the_waiting);
}

// Whether `served` is the slot whose thread has the counts.
bool IsTheSlot(const Served *absl_nullable served) {
  return served == the_slot && IsLow(the_slot) && IsLow(the_fetching) &&
         IsLow(the_started) && IsLow(the_in_pages);
}

// Whether the names of a turn are where no object is.
// `held` is the variable of HoldNoOps.
bool IsGoingOn(const Part *absl_nullable part, size_t held) {
  return IsAPartOfAQueue(part) && taken == 1 && has_held == (held != 0 ? 1 : 0);
}

// Before the first slot is taken, all are in the list that the function has of
// its own: one in two lists would be had twice, and one in none would be lost.
bool IsNotBegun(const SharedList &old, const SharedList &own) {
  return taken == 0 && old.empty() && own.first_ == the_first;
}

bool AreNamesOfATurn() {
  return IsLow(the_request) && IsLow(the_interrupt) &&
         IsLow(the_interrupt_is_due) && IsLow(the_cancelled) &&
         IsLow(the_held) && IsLow(the_unread) && IsLow(the_replies) &&
         IsLow(has_read) && IsLow(the_reading_is_left) && IsLow(woken);
}

bool AreNamesOfANewSlot() {
  return IsLow(the_device) && IsLow(the_queue_number) && IsLow(the_pool) &&
         IsLow(the_payload_size) && IsLow(the_buffers) && IsLow(the_place);
}

// The pool of `queue`, if it has one.
const PayloadPool *absl_nullable PoolOf(const Queue &queue) {
  return queue.pool.has_value() ? &*queue.pool : nullptr;
}

// Whether the two, which are objects, have no byte in common.
bool AreApart(const Lane &lane, const Queue &queue) {
  auto one = std::bit_cast<uintptr_t>(&lane);
  auto other = std::bit_cast<uintptr_t>(&queue);
  return one + sizeof(lane) <= other || other + sizeof(queue) <= one;
}

// Whether the_thread is an object that is apart from `other`, which is one.
template <typename T>
bool IsApartFromTheThread(const T &other) {
  auto at = std::bit_cast<uintptr_t>(&other);
  auto thread = std::bit_cast<uintptr_t>(the_thread);
  return IsAnObject(the_thread) &&
         (at + sizeof(other) <= thread || thread + sizeof(OfThread) <= at);
}

// Whether `interrupted` is an optional: that it has a value is a byte of 0
// or 1.
bool HasAnOptional(const Served &served) {
  struct Parts {
    uint64_t value;
    unsigned char has_value;
  };
  static_assert(sizeof(Parts) == sizeof(served.interrupted));
  return reinterpret_cast<const Parts *>(&served.interrupted)->has_value <= 1;
}

bool IsOfTheThread(const Served &served) {
  return served.of_.load(std::memory_order_relaxed) == the_thread;
}
bool IsNobodys(const Served &served) {
  return served.of_.load(std::memory_order_relaxed) == nullptr;
}

// Whether `served` is a slot of the_thread.
bool IsWhole(const Served &served) {
  return IsOfTheThread(served) && IsApartFromTheThread(served);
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

bool Given::IsCountedAsCome() const {
  return Waits(*the_slot) && the_thread->fetching == the_fetching - 1 &&
         IsOfTheThread(*the_slot);
}
// Another thread's ring does not have the pages (OfThread::in_pages).
bool Given::IsListedByItsPages() const {
  const auto *list = reinterpret_cast<const SharedList *>(this);
  if (the_in_pages != 0) return list == &the_thread->in_pages;
  return list == &the_thread->arrived;
}
// A request that has gone since is not its own.
bool Given::IsInterruptedIfDue() const {
  const RingSlot &slot = reinterpret_cast<const Served *>(this)->slot_;
  bool is_its = the_cancelled != 0 ||
                (the_interrupt_is_due != 0 && the_interrupt == the_request);
  return slot.header_.unique == the_request && (!is_its || slot.interrupted_);
}
bool Given::IsCountedAsEnded() const {
  return the_thread->fetching == the_fetching - 1 && IsNobodys(*the_slot);
}
bool Given::IsCountedAsFetched() const {
  return the_thread->fetching == the_fetching + 1 && IsOfTheThread(*the_slot);
}
bool Given::IsCountedAsAnswered() const {
  return the_thread->started == the_started - 1 && IsNobodys(*the_slot) &&
         the_in_pages == 0;
}
bool Given::IsCountedAsSent() const {
  return the_thread->started == the_started - 1 && the_thread->sent &&
         the_in_pages != 0;
}
bool Given::WaitsForItsReply() const { return !IsAnswered(); }
bool Given::IsANoOpThatWaits() const {
  const auto *slot = reinterpret_cast<const RingSlot *>(this);
  return slot->unanswered_ && slot->header_.opcode == FUSE_NOTIFY_REPLY;
}
bool Given::IsANoOpWithItsReply(const SharedSlot &noop) const {
  return !Waits(noop);
}

bool GivesWhatWasListed(const SharedList *absl_nonnull list,
                        const SharedSlot *absl_nullable slot) {
  return slot == nullptr || (IsAnObject(static_cast<const Served *>(slot)) &&
                             (list == &the_thread->answered) != Waits(*slot) &&
                             HasAnOptional(static_cast<const Served &>(*slot)));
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
  return Waits(*served) != is_taken && IsWhole(*served) &&
         the_thread->started == the_started;
}

bool SaysOfThePages(
    const std::optional<co::syscalls::RegisteredBuffer> *absl_nonnull returned,
    const RingSlot *absl_nonnull /*slot*/) {
  struct Parts {
    co::syscalls::RegisteredBuffer value;
    unsigned char has_value;
  };
  static_assert(sizeof(Parts) == sizeof(*returned));
  unsigned char is_in_pages =
      reinterpret_cast<const Parts *>(returned)->has_value;
  return is_in_pages == the_in_pages && is_in_pages <= 1;
}

// Of Served::Answer, as slots_answered.txt proves.
bool IsStillHeld(const Served *absl_nonnull /*slot*/, bool is_answered) {
  return !is_answered;
}
bool StillWaits(const Served *absl_nonnull slot, bool is_answered) {
  return is_answered || Waits(*slot);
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
  absl::Status status;
  served->arrivals_.Fetched(served->slot_, status);
  return true;
}
bool ACopiedRequestIsListedOnce(Served *absl_nonnull served) {
  slot_is_held(served);
  absl::Status status;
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
    ~Place() {}
    absl::Status status;
  } end;
  an_end_is_put(&end.status);
  slot_is_held(served);
  served->arrivals_.Fetched(served->slot_, end.status);
  slot_is_kept(served);
  return true;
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

// Owed, as a claim of CpuShare's own: Claim gives only what it or Give took
// from the `arrived` of a thread.
bool GivesAClaimedOne(const CpuShare *absl_nonnull /*share*/, size_t /*t*/,
                      const SharedList *absl_nonnull /*arrived*/,
                      const SharedList *absl_nonnull /*answered*/,
                      const SharedSlot *absl_nullable slot) {
  return slot == nullptr ||
         (IsAnObject(static_cast<const Served *>(slot)) && Waits(*slot) &&
          HasAnOptional(static_cast<const Served &>(*slot)));
}
bool IsAQueueOfThePart(const Queue *absl_nullable queue,
                       const Part *absl_nullable part) {
  return IsAnObject(queue) && IsAnObject(part) && &part->mine == the_thread;
}
// As slots_next.txt proves.
bool IsNext(const Queue *absl_nonnull /*queue*/,
            const Part *absl_nonnull /*part*/,
            const SharedSlot *absl_nullable slot) {
  return slot == nullptr ||
         (IsAnObject(static_cast<const Served *>(slot)) && Waits(*slot) &&
          HasAnOptional(static_cast<const Served &>(*slot)));
}
bool TheNextSlotWaits(Queue *absl_nonnull queue, Part *absl_nonnull part) {
  const SharedSlot *slot = Lane::NextOf(*queue, *part);
  if (slot != nullptr) slot_is_kept(slot);
  return slot == nullptr ||
         (Waits(*slot) && HasAnOptional(static_cast<const Served &>(*slot)));
}

// It is an optional of three bools: each of its bytes is 0 or 1.
bool GivesAnEnd(const CpuShare *absl_nonnull /*share*/, size_t /*t*/,
                const SharedList *absl_nonnull /*answered*/, size_t /*started*/,
                size_t /*open*/, uint32_t ended) {
  constexpr uint32_t kBools = 0x01010101;
  const bool has_value = ended >> 24 != 0;
  const bool read_again = has_value && (ended >> 8 & 1) != 0;
  const bool held = has_value && (ended >> 16 & 1) != 0;
  const unsigned char sent =
      *reinterpret_cast<const unsigned char *>(&the_thread->sent);
  return (ended & ~kBools) == 0 && the_held == (held ? 1 : 0) &&
         the_unread == (read_again ? 1 : 0) && sent <= 1 &&
         the_replies == (sent != 0 || !the_thread->answered.empty() ? 1 : 0);
}
bool SaysWhatIsLeft(const CpuShare *absl_nonnull /*share*/, size_t /*t*/,
                    bool is_left) {
  return is_left == (the_reading_is_left == 1) && the_reading_is_left <= 1 &&
         has_read == 0;
}
bool IsRead(const DeviceReader *absl_nonnull /*reader*/) {
  return has_read == 1;
}
// Of the lock that ends a round of TakeTurn's loop, which begins only once what
// was left is read (IsInATurn). Before Run this says nothing.
bool HasReadIfLeft(const absl::Mutex *absl_nonnull /*mutex*/) {
  return has_read == the_reading_is_left;
}
bool Given::IsLeftToRead() const { return the_reading_is_left == 1; }
// What slots_next.txt proves, and what the slot has then.
bool IsNextToStart(const Queue *absl_nonnull queue,
                   const Part *absl_nonnull part,
                   const SharedSlot *absl_nullable slot) {
  if (!IsNext(queue, part, slot)) return false;
  if (slot == nullptr) return true;
  const auto &served = static_cast<const Served &>(*slot);
  return served.slot_.header_.unique == the_request &&
         served.interrupted.has_value() == (the_interrupt_is_due != 0) &&
         (the_interrupt_is_due == 0 || *served.interrupted == the_interrupt);
}
// It changes nothing. Another thread may have set `cancel_all_` by then.
bool LetsGo(const absl::Mutex *absl_nonnull /*mutex*/,
            const Lane *absl_nonnull lane) {
  const unsigned char cancelled =
      *reinterpret_cast<const unsigned char *>(&lane->cancel_all_);
  return cancelled <= 1 && cancelled == the_cancelled;
}
bool HasTakenSent(const Part *absl_nonnull part) { return !part->mine.sent; }
bool HasSent(const Part *absl_nonnull /*part*/) { return woken == 0; }
bool IsWoken(const Lane *absl_nonnull /*lane*/) { return woken == 1; }
// That a slot waits still after Interrupt and Start is owed: the two call the
// server, and TakeReply alone ends the wait.
bool StillWaitsInTheRing(const RingSlot *absl_nonnull slot, uint64_t unique) {
  return slot->unanswered_ && slot->header_.unique == the_request &&
         (unique != the_request || slot->interrupted_);
}
bool WaitsForItsServer(const Served *absl_nonnull slot,
                       const OfThread *absl_nonnull /*by*/) {
  return Waits(*slot);
}
bool IsThePartOf(const Lane *absl_nullable lane,
                 const Part *absl_nullable part) {
  return IsALane(lane) && IsAnObject(part) && &part->mine == the_thread;
}
// `queue` is the variable of TakeTurn.
bool IsInATurn(const Lane *absl_nullable lane, const Part *absl_nullable part,
               const Queue *absl_nullable queue) {
  return IsThePartOf(lane, part) && IsAnObject(queue) && IsLow(has_read) &&
         IsLow(the_reading_is_left) && has_read == the_reading_is_left;
}
bool IsATurn(const Lane *absl_nullable lane, const Part *absl_nullable part) {
  return IsThePartOf(lane, part) && IsAnObject(&part->queue) &&
         AreNamesOfATurn();
}
bool EachClaimedSlotIsStartedAndKept(Lane *absl_nonnull lane,
                                     Part *absl_nonnull part) {
  const bool looks = lane->TakeTurn(*part);
  return looks == (the_held != 0 && the_replies != 0) && woken == the_unread &&
         (the_thread->fetching != 0 || lane->look_);
}

bool IsALaneToAddTo(const Lane *absl_nullable lane,
                    const Part *absl_nullable part,
                    const bedrock::FileDescriptor *absl_nullable device,
                    size_t payload_size) {
  if (!IsATurn(lane, part) || !AreNamesOfANewSlot()) return false;
  const Queue &queue = part->queue;
  return AreApart(*lane, queue) && IsAnObject(device) && device == the_device &&
         payload_size == the_payload_size && queue.number == the_queue_number &&
         PoolOf(queue) == the_pool &&
         (queue.shared ? queue.places : lane->places_) == the_place;
}
// It reads what no thread writes.
bool SaysTheBuffers(const PayloadPool *absl_nonnull /*pool*/, size_t buffers) {
  return buffers == the_buffers;
}
bool Given::IsOfTheQueueWithMemory(const bedrock::FileDescriptor &device,
                                   uint16_t queue, size_t payload_size) const {
  return &device == the_device && queue == the_queue_number &&
         the_pool == nullptr && payload_size == the_payload_size;
}
bool Given::IsOfTheQueueWithPool(const bedrock::FileDescriptor &device,
                                 uint16_t queue, const PayloadPool &pool,
                                 uint16_t place) const {
  return &device == the_device && queue == the_queue_number &&
         &pool == the_pool && place == the_place;
}
bool Given::IsForTheThread(const std::byte &by) const {
  return &by == reinterpret_cast<const std::byte *>(the_thread);
}
bool Given::IsToldWhatIsOpen(size_t open) const {
  return open == the_thread->fetching;
}
bool IsNewMemory(size_t size, const void *absl_nullable memory) {
  return size != sizeof(Served) ||
         IsAnObject(static_cast<const Served *>(memory));
}
bool IsNewWithMemory(const Served *absl_nonnull served,
                     const bedrock::FileDescriptor *absl_nonnull /*device*/,
                     uint16_t /*queue*/, size_t /*payload_size*/) {
  return !Waits(*served);
}
bool IsNewWithPool(const Served *absl_nonnull served,
                   const bedrock::FileDescriptor *absl_nonnull /*device*/,
                   uint16_t /*queue*/, const PayloadPool *absl_nonnull /*pool*/,
                   uint16_t /*place*/) {
  return !Waits(*served);
}
bool ANewSlotIsFetchedOnce(Lane *absl_nonnull lane, Part *absl_nonnull part,
                           const bedrock::FileDescriptor *absl_nonnull device,
                           size_t payload_size) {
  const bool has_room =
      the_pool == nullptr ||
      (part->queue.places < the_buffers && the_place < co::Ring::kMostBuffers);
  return lane->AddSlot(*part, *device, payload_size) == has_room;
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
