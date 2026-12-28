// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What a file system may tell the kernel of its own accord.
#ifndef FUSEWIRE_NOTICES_H_
#define FUSEWIRE_NOTICES_H_

#include <cstdint>

#include "absl/status/status.h"
#include "bedrock/fd.h"

namespace fusewire {

// Each of these may be sent by a coroutine that answers a request, about any
// node, that request's included. One that the kernel carries out under a lock
// which the program of a waiting request can hold has no place here: it would
// wait for the reply, and the reply for it. Of the others that
// FUSE_NOTIFY_INVAL_INODE and FUSE_NOTIFY_INVAL_ENTRY can do, some are such.

// Has the kernel ask again for the attributes of `node`, which it may have been
// told to keep. OK too if it does not know the node, and so keeps nothing of
// it. `device` is the FUSE device. From any thread.
//
// It takes no lock that a waiting request holds
// (fs/fuse/inode.c:fuse_reverse_inval_inode, Linux v7.3-rc7).
// Pinned: FuseInvalInodeFactsTest.ItIsTakenWhileARequestOnTheInodeIsServed
absl::Status DropAttributes(const bedrock::FileDescriptor &device,
                            uint64_t node);

}  // namespace fusewire

#endif  // FUSEWIRE_NOTICES_H_
