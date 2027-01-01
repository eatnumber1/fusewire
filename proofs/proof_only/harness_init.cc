// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// crux-llvm harness for the answer to INIT: for whatever flags a kernel offers,
// whatever a file system asks to grant of them and whatever limits it names,
// the answer has the flags that were offered and asked for, no other, and the
// limits as they were named. No kernel refuses that answer, and of a limit that
// is 0 it keeps its own (init_answer.h, from the table). That what a file
// system grants and names is what it can serve is its own to prove, and so is
// that it grants FUSE_ALLOW_IDMAP only with FUSE_POSIX_ACL, or where the mount
// has default_permissions: a kernel refuses the answer else.
#include <linux/fuse.h>

#include <cstdint>

#include "bedrock/proof/crucible.h"
#include "bedrock/span_of.h"
#include "fusewire/fuse_wire.h"
#include "proofs/harness_common.h"
#include "proofs/init_answer.h"

namespace dcfs {
namespace {

constexpr int kUpper = 32;  // where flags2 begins

void CheckLimits(const fuse_init_out &out, const InitLimits &limits) {
  Check(out.max_readahead == limits.max_readahead, "max-readahead");
  Check(out.max_background == limits.max_background, "max-background");
  Check(out.max_write == limits.max_write, "max-write");
  Check(out.max_pages == limits.max_pages, "max-pages");
  Check(out.time_gran == limits.time_gran, "time-gran");
  Check(out.max_stack_depth == limits.max_stack_depth, "stack-depth");
  // A request timeout would end the connection.
  Check(out.congestion_threshold == 0 && out.request_timeout == 0 &&
            out.map_alignment == 0,
        "limits-unset");
  Check(!IsCongestionThresholdTakenByAnyKernel(out), "own-congestion");
  Check(!IsRequestTimeoutTakenByAnyKernel(out), "own-timeout");
  Check(limits.max_background != 0 || !IsMaxBackgroundTakenByAnyKernel(out),
        "own-background");
}

// A file system's own to rule out (see above).
bool IsIdmapWithoutAcl(uint64_t flags) {
  return (flags & FUSE_ALLOW_IDMAP) != 0 && (flags & FUSE_POSIX_ACL) == 0;
}

}  // namespace
}  // namespace dcfs

int main() {
  auto offered = static_cast<uint64_t>(dcfs::CrucibleInt64("offered"));
  // One grant of any flags at once is every row of grants there is.
  auto asked = static_cast<uint64_t>(dcfs::CrucibleInt64("asked"));
  dcfs::InitGrants grants(dcfs::InitOffer{.flags = offered});
  bool granted = grants.Grant(dcfs::InitFlag{asked});
  dcfs::Check(granted == ((offered & asked) != 0), "verdict");
#ifdef VACUITY_REFUSE
  dcfs::Check(granted, "vacuity-refuse");
#endif
#ifdef VACUITY_ACCEPT
  dcfs::Check(!granted, "vacuity-accept");
#endif
  dcfs::InitLimits limits{
      .max_readahead =
          static_cast<uint32_t>(dcfs::CrucibleInt64("max_readahead")),
      .max_background =
          static_cast<uint16_t>(dcfs::CrucibleInt64("max_background")),
      .max_write = static_cast<uint32_t>(dcfs::CrucibleInt64("max_write")),
      .max_pages = static_cast<uint16_t>(dcfs::CrucibleInt64("max_pages")),
      .time_gran = static_cast<uint32_t>(dcfs::CrucibleInt64("time_gran")),
      .max_stack_depth =
          static_cast<uint32_t>(dcfs::CrucibleInt64("max_stack_depth"))};
  auto body = dcfs::EncodeInit(grants, limits);
  static_assert(sizeof(body) == sizeof(fuse_init_out));
  auto out = dcfs::Load<fuse_init_out>(body);
  dcfs::Check(out.major == FUSE_KERNEL_VERSION, "major");
  dcfs::Check(out.minor == FUSE_KERNEL_MINOR_VERSION, "minor");
  uint64_t flags = out.flags | (uint64_t{out.flags2} << dcfs::kUpper);
  dcfs::Check((flags & ~offered) == 0, "granted-unoffered");
  dcfs::Check(flags == (offered & asked), "flags");
  dcfs::Check(
      !dcfs::IsInitRefusedByAnyKernel(out) || dcfs::IsIdmapWithoutAcl(flags),
      "refused");
  dcfs::CheckLimits(out, limits);
  return 0;
}
