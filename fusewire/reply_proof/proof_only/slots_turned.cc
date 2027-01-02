// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What slots_next.txt, slots_started.txt and slots_added.txt prove: a turn
// starts each slot that it claims and keeps it, and a new slot is fetched, once
// (thread_slots.h).
#include <bit>
#include <climits>
#include <cstddef>
#include <cstdint>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/fd.h"
#include "fusewire/cpu_share.h"
#include "fusewire/device_messages.h"
#include "fusewire/payload_pool.h"
#include "fusewire/reply_proof/proof_only/thread_slots.h"
#include "fusewire/ring_slot.h"
#include "fusewire/shared_list.h"
#include "ringwork/ring.h"

namespace fusewire {

// The names that those files have.
extern "C" {
// NOLINTBEGIN(readability-identifier-naming): the variables of the claims,
// which have no value here.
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
// NOLINTEND(readability-identifier-naming)
// Whether ReadNext was called since Run: 0 or 1. Nobody else writes it.
extern unsigned char has_read;
// Whether Wake was called since SendReplies: 0 or 1.
extern unsigned char woken;
// NOLINTBEGIN(readability-identifier-naming): the variables of the claims,
// which have no value here.
// What a new slot is to be made of: the device, the number of its queue, its
// pool, which is null if it has none, or else the size of its own memory. Of
// the pool: how many buffers it has, and which is the slot's.
extern const bedrock::FileDescriptor *absl_nonnull const the_device;
extern const uint16_t the_queue_number;
extern const PayloadPool *absl_nullable const the_pool;
extern const size_t the_payload_size;
extern const size_t the_buffers;
extern const size_t the_place;
// NOLINTEND(readability-identifier-naming)

bool GivesAClaimedOne(const CpuShare *absl_nonnull share, size_t t,
                      const SharedList *absl_nonnull arrived,
                      const SharedList *absl_nonnull answered,
                      const SharedSlot *absl_nullable slot);
bool IsAQueueOfThePart(const Queue *absl_nullable queue,
                       const Part *absl_nullable part);
bool IsNext(const Queue *absl_nonnull queue, const Part *absl_nonnull part,
            const SharedSlot *absl_nullable slot);
bool TheNextSlotWaits(Queue *absl_nonnull queue, Part *absl_nonnull part)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(queue->mutex);
bool GivesAnEnd(const CpuShare *absl_nonnull share, size_t t,
                const SharedList *absl_nonnull answered, size_t started,
                size_t open, uint32_t ended);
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
bool StillWaitsInTheRing(const RingSlot *absl_nonnull slot, uint64_t unique);
bool WaitsForItsServer(const Served *absl_nonnull slot,
                       const OfThread *absl_nonnull by);
bool IsThePartOf(const Lane *absl_nullable lane,
                 const Part *absl_nullable part);
bool IsInATurn(const Lane *absl_nullable lane, const Part *absl_nullable part,
               const Queue *absl_nullable queue);
bool IsATurn(const Lane *absl_nullable lane, const Part *absl_nullable part);
bool EachClaimedSlotIsStartedAndKept(Lane *absl_nonnull lane,
                                     Part *absl_nonnull part);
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
}

namespace {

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

}  // namespace

// A request that has gone since is not its own.
bool Given::IsInterruptedIfDue() const {
  const RingSlot &slot = reinterpret_cast<const Served *>(this)->slot_;
  bool is_its = the_cancelled != 0 ||
                (the_interrupt_is_due != 0 && the_interrupt == the_request);
  return slot.header_.unique == the_request && (!is_its || slot.interrupted_);
}

bool Given::WaitsForItsReply() const { return !IsAnswered(); }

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
  // source: CpuShare::End's result, whose members are these bytes in turn.
  constexpr uint32_t kBools = 0x01010101;
  auto is_set = [ended](int byte) {
    return (ended >> (byte * CHAR_BIT) & 1) != 0;
  };
  bool has_value = ended >> (sizeof(ended) - 1) * CHAR_BIT != 0;
  bool read_again = has_value && is_set(1);
  bool held = has_value && is_set(2);
  unsigned char sent =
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

// What slots_next.txt proves, and what the slot has then.
bool IsNextToStart(const Queue *absl_nonnull queue,
                   const Part *absl_nonnull part,
                   const SharedSlot *absl_nullable slot) {
  if (!IsNext(queue, part, slot)) return false;
  if (slot == nullptr) return true;
  const auto &served = static_cast<const Served &>(*slot);
  return served.slot_.header_.unique == the_request &&
         served.interrupted.has_value() == (the_interrupt_is_due != 0) &&
         served.interrupted.value_or(the_interrupt) == the_interrupt;
}

// It changes nothing. Another thread may have set `cancel_all_` by then.
bool LetsGo(const absl::Mutex *absl_nonnull /*mutex*/,
            const Lane *absl_nonnull lane) {
  unsigned char cancelled =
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
  bool looks = lane->TakeTurn(*part);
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

// The prover finds the object of a member by `this`, so these are members too.
// NOLINTBEGIN(readability-convert-member-functions-to-static): as said above.
bool Given::IsLeftToRead() const { return the_reading_is_left == 1; }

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
// NOLINTEND(readability-convert-member-functions-to-static)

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
  bool has_room = the_pool == nullptr || (part->queue.places < the_buffers &&
                                          the_place < co::Ring::kMostBuffers);
  return lane->AddSlot(*part, *device, payload_size) == has_room;
}

}  // namespace fusewire
