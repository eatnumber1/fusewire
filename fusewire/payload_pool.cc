// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/payload_pool.h"

#include <linux/fuse.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/unforked_memory.h"
#include "fusewire/ring_command.h"
#include "ringwork/co.h"
#include "ringwork/io.h"

namespace fusewire {
namespace {

// The command `operation`, which the kernel answers at once.
co::Co<absl::Status> Command(std::string_view name,
                             const bedrock::FileDescriptor &device,
                             fuse_uring_cmd operation,
                             fuse_uring_cmd_req request) {
  absl::StatusOr<int> done = co_await co::OnRing(
      name,
      [&](co::RingEntry &entry) {
        PrepareCommand(entry, device, operation, request);
      },
      [] { return -EOPNOTSUPP; });
  co_return done.status();
}

}  // namespace

absl::StatusOr<PayloadPool> PayloadPool::ForPayloadsOf(size_t payload_size) {
  // The kernel's length of a pool has 32 bits.
  size_t buffers = std::numeric_limits<uint32_t>::max() / payload_size;
  ASSIGN_OR_RETURN(bedrock::UnforkedMemory memory,
                   bedrock::UnforkedMemory::OfSize(buffers * payload_size));
  return PayloadPool(std::move(memory), payload_size);
}

co::Co<absl::Status> PayloadPool::MakeQueue(
    const bedrock::FileDescriptor &device, uint16_t queue) {
  fuse_uring_cmd_req request = {};
  request.flags = FUSE_URING_ZERO_COPY;
  request.qid = queue;
  co_return co_await Command("FUSE_IO_URING_CMD_ADD_QUEUE", device,
                             FUSE_IO_URING_CMD_ADD_QUEUE, request);
}

co::Co<absl::Status> PayloadPool::GiveTo(const bedrock::FileDescriptor &device,
                                         uint16_t queue) const {
  fuse_uring_cmd_req request = {};
  request.qid = queue;
  // By its address: a registered buffer would have all of its memory at once.
  request.bufpool.uaddr = reinterpret_cast<uintptr_t>(memory_.bytes().data());
  request.bufpool.len = static_cast<uint32_t>(memory_.bytes().size());
  co_return co_await Command("FUSE_IO_URING_CMD_ADD_BUFPOOL", device,
                             FUSE_IO_URING_CMD_ADD_BUFPOOL, request);
}

}  // namespace fusewire
