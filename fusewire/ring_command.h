// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_RING_COMMAND_H_
#define FUSEWIRE_RING_COMMAND_H_

#include <liburing.h>
#include <liburing/io_uring.h>
#include <linux/fuse.h>

#include <algorithm>
#include <span>

#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "ringwork/io.h"

namespace fusewire {

// Makes `entry` the command `operation` of FUSE over io_uring, with what
// `request` says of it, for the FUSE device `device`.
inline void PrepareCommand(co::RingEntry &entry,
                           const bedrock::FileDescriptor &device,
                           fuse_uring_cmd operation,
                           const fuse_uring_cmd_req &request) {
  io_uring_prep_rw(IORING_OP_URING_CMD, &entry.sqe, -1, nullptr, 0, 0);
  entry.SetFd(device);
  entry.sqe.cmd_op = operation;
  std::ranges::copy(std::as_bytes(bedrock::SpanOf(&request, 1)),
                    entry.command().begin());
}

}  // namespace fusewire

#endif  // FUSEWIRE_RING_COMMAND_H_
