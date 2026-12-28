// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// crux-llvm harness for the reply to an open: each flag is set exactly if the
// answer asks for it, passthrough exactly with a backing id, and the handle and
// the id are the answer's. It is apart from harness_computed.cc because the
// solver takes minutes to find a planted bug here after the timeouts there.
#include <linux/fuse.h>

#include <cstdint>

#include "bedrock/proof/crucible.h"
#include "bedrock/span_of.h"
#include "fusewire/fuse_wire.h"
#include "proofs/harness_common.h"

namespace dcfs {
namespace {

void CheckOpen() {
  OpenReply open;
  open.fh = static_cast<uint64_t>(CrucibleInt64("fh"));
  // What the answer says of it. (Asked of the optional itself, the optimizer
  // reads the value of an empty one too, which is no value: the tool says so.)
  uint32_t flags = 0;
  int32_t id = 0;
  if ((CrucibleInt8("has_id") & 1) != 0) {
    flags = FOPEN_PASSTHROUGH;
    id = static_cast<int32_t>(CrucibleInt64("backing_id"));
    open.backing_id = id;
  }
  open.no_flush = (CrucibleInt8("no_flush") & 1) != 0;
  if (open.no_flush) flags |= FOPEN_NOFLUSH;
  open.direct_io = (CrucibleInt8("direct_io") & 1) != 0;
  if (open.direct_io) flags |= FOPEN_DIRECT_IO;
  open.parallel_direct_writes = (CrucibleInt8("parallel") & 1) != 0;
  if (open.parallel_direct_writes) flags |= FOPEN_PARALLEL_DIRECT_WRITES;
  open.keep_listing = (CrucibleInt8("keep_listing") & 1) != 0;
  if (open.keep_listing) flags |= FOPEN_CACHE_DIR | FOPEN_KEEP_CACHE;
  auto out = Load<fuse_open_out>(EncodeOpen(open));
  Check(out.fh == open.fh, "fh");
  Check(out.open_flags == flags, "open-flags");
  Check(out.backing_id == id, "backing-id");
}

}  // namespace
}  // namespace dcfs

int main() {
  dcfs::CheckOpen();
#ifdef VACUITY_ACCEPT
  dcfs::Check(false, "vacuity-accept");
#endif
#ifdef VACUITY_REFUSE
  dcfs::Check(false, "vacuity-refuse");
#endif
  return 0;
}
