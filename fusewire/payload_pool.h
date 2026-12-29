// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_PAYLOAD_POOL_H_
#define FUSEWIRE_PAYLOAD_POOL_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/unforked_memory.h"
#include "ringwork/co.h"

namespace fusewire {

// The memory that all slots of one queue of the kernel share for payloads:
// zero copy wants that (Linux v7.3, fs/fuse/dev_uring.c). A request whose
// payload is copied has one buffer of it until its reply, and one that finds
// none free waits in the kernel, where the server can't see it. So a queue has
// at most as many slots as its pool has buffers.
class PayloadPool {
 public:
  // The largest pool that the kernel takes, of buffers of `payload_size`
  // bytes, which is AnswerInit's and exact: the kernel cuts the pool by its own
  // size, and can't make it larger later.
  // Only what is used takes memory: the kernel gives a request the first buffer
  // that is free. Fails where the process may not have so many addresses.
  static absl::StatusOr<PayloadPool> ForPayloadsOf(size_t payload_size);

  // Makes the kernel's queue `queue` one for zero copy, before anything else
  // about it. It then takes no slot until GiveTo has given it a pool. Where
  // this fails the kernel is as before: EPERM without CAP_SYS_ADMIN, and EINVAL
  // before Linux 7.3.
  static co::Co<absl::Status> MakeQueue(const bedrock::FileDescriptor &device,
                                        uint16_t queue);
  // Gives this to a queue that MakeQueue has made, once.
  co::Co<absl::Status> GiveTo(const bedrock::FileDescriptor &device,
                              uint16_t queue) const;

  // How many there are.
  size_t buffers() const { return memory_.bytes().size() / payload_size_; }
  // The buffer that starts at `offset`.
  std::span<char> At(size_t offset) {
    return memory_.bytes().subspan(offset, payload_size_);
  }

 private:
  PayloadPool(bedrock::UnforkedMemory memory, size_t payload_size)
      : memory_(std::move(memory)), payload_size_(payload_size) {}

  bedrock::UnforkedMemory memory_;
  size_t payload_size_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_PAYLOAD_POOL_H_
