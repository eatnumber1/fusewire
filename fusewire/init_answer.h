// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The first exchange of a connection, on the FUSE device.
#ifndef FUSEWIRE_INIT_ANSWER_H_
#define FUSEWIRE_INIT_ANSWER_H_

#include <cstddef>

#include "absl/functional/function_ref.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"

namespace fusewire {

// How large the payload of a request or of its reply can be.
struct PayloadSize {
  // The kernel's own number, or more.
  size_t bytes = 0;
  // Whether it is just the kernel's. The kernel may allow a request fewer pages
  // than the reply to FUSE_INIT names, and doesn't say so. That makes no
  // difference where a write may be as large as all of them.
  bool exact = false;
};

// Reads the FUSE_INIT that waits in `device` once the mount is made
// (fs/fuse/inode.c:fuse_send_init, Linux v6.18), and answers it with what
// `choose` returns and FUSE over io_uring. After this the kernel holds requests
// back until every queue has a RingSlot. Lookups and reads of one directory
// come one at a time unless `choose` grants FUSE_PARALLEL_DIROPS, for a server
// that can answer them on several threads at once.
//
// Returns the size that a RingSlot of the connection needs. When the kernel
// does not offer the ring, or `choose` fails, nothing is answered, and the
// caller ends the connection.
absl::StatusOr<PayloadSize> AnswerInit(
    const bedrock::FileDescriptor &device,
    absl::FunctionRef<absl::StatusOr<dcfs::InitChoice>(const dcfs::InitOffer &)>
        choose);

}  // namespace fusewire

#endif  // FUSEWIRE_INIT_ANSWER_H_
