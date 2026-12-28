// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// crux-llvm harness for what the encoders of an answer compute or decide; a
// field they copy is a test's (fuse_wire_test), but for a lock's and POLL's. An
// object's device number is the kernel's new_encode_dev of it, no 32-bit field
// loses a value the kernel's statx can say, a finite timeout is its whole
// seconds and the nanoseconds left, passthrough is said exactly with a backing
// id, and a copy's count is whole in either width. Of the three times mtime
// alone is proved. Which values are possible, each check assumes.
#include <fcntl.h>
#include <linux/fuse.h>
#include <linux/stat.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>

#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "absl/time/time.h"
#include "bedrock/proof/crucible.h"
#include "bedrock/span_of.h"
#include "fusewire/fuse_wire.h"
#include "proofs/harness_common.h"

namespace dcfs {
namespace {

constexpr uint32_t kAny32 = std::numeric_limits<uint32_t>::max();
// What is less than a second.
constexpr uint64_t kLargestNanoseconds = 999'999'999;

uint64_t Any(std::string_view what, uint64_t most) {
  auto value = static_cast<uint64_t>(CrucibleInt64(what.data()));
  Assume(value <= most);
  return value;
}

// include/linux/kdev_t.h:new_encode_dev (Linux v6.12 and v7.3-rc7).
uint32_t NewEncodeDev(uint32_t major, uint32_t minor) {
  constexpr uint32_t kLowMinor = 0xff;  // `minor & 0xff` there
  constexpr int kMajorAt = 8;           // `major << 8` there
  constexpr int kHighMinorBy = 12;      // `(minor & ~0xff) << 12` there
  return (minor & kLowMinor) | (major << kMajorAt) |
         ((minor & ~kLowMinor) << kHighMinorBy);
}

// The kernel's own ranges: 12 and 20 bits (MINORBITS), and u32 for nlink and
// blksize (include/linux/stat.h:struct kstat).
constexpr uint32_t kLargestMajor = 0xfff;
constexpr uint32_t kLargestMinor = 0xfffff;  // MINORBITS

void CheckAttr() {
  auto major = static_cast<uint32_t>(Any("major", kLargestMajor));
  auto minor = static_cast<uint32_t>(Any("minor", kLargestMinor));
  struct stat st = {};
  st.st_rdev = makedev(major, minor);
  st.st_nlink = Any("nlink", kAny32);
  st.st_blksize = static_cast<blksize_t>(Any("blksize", kAny32));
  st.st_mtim.tv_nsec =
      static_cast<int64_t>(Any("nanoseconds", kLargestNanoseconds));
  st.st_mtim.tv_sec = CrucibleInt64("seconds");
  auto out = Load<fuse_attr_out>(EncodeAttr(st, absl::ZeroDuration()));
  Check(out.attr.rdev == NewEncodeDev(major, minor), "rdev");
  Check(out.attr.nlink == st.st_nlink, "nlink");
  Check(std::cmp_equal(out.attr.blksize, st.st_blksize), "blksize");
  Check(std::cmp_equal(out.attr.mtimensec, st.st_mtim.tv_nsec), "nanoseconds");
  // A time before 1970 goes as the kernel takes it back (time64_t).
  Check(out.attr.mtime == std::bit_cast<uint64_t>(st.st_mtim.tv_sec),
        "seconds");
  Check(out.attr_valid == 0 && out.attr_valid_nsec == 0, "no-timeout");
}

// The birth time is said exactly if it is known, the device number is the
// kernel's own two halves, and no 32-bit field loses a value.
void CheckStatx() {
  auto major = static_cast<uint32_t>(Any("statx_major", kLargestMajor));
  auto minor = static_cast<uint32_t>(Any("statx_minor", kLargestMinor));
  struct stat st = {};
  st.st_rdev = makedev(major, minor);
  st.st_nlink = Any("statx_nlink", kAny32);
  st.st_blksize = static_cast<blksize_t>(Any("statx_blksize", kAny32));
  // Asked of the variable and not of the optional: see CheckOpen.
  uint32_t mask = STATX_BASIC_STATS;
  std::optional<absl::Time> birth_time;
  if ((CrucibleInt8("has_birth_time") & 1) != 0) {
    mask |= STATX_BTIME;
    birth_time = absl::UnixEpoch();
  }
  auto out =
      Load<fuse_statx_out>(EncodeStatx(st, birth_time, absl::ZeroDuration()));
  Check(out.stat.mask == mask, "statx-mask");
  Check(out.stat.rdev_major == major && out.stat.rdev_minor == minor,
        "statx-rdev");
  Check(out.stat.nlink == st.st_nlink, "statx-nlink");
  Check(std::cmp_equal(out.stat.blksize, st.st_blksize), "statx-blksize");
}

// Of a finite one, none negative. (An infinite one, and a negative, are a
// test's: FuseWireTimeoutTest.ConvertsExactly.)
void CheckTimeout() {
  uint64_t seconds =
      Any("timeout_seconds", std::numeric_limits<int64_t>::max());
  uint64_t nanoseconds = Any("timeout_nanoseconds", kLargestNanoseconds);
  WireTimeout out =
      ToWireTimeout(absl::Seconds(static_cast<int64_t>(seconds)) +
                    absl::Nanoseconds(static_cast<int64_t>(nanoseconds)));
  Check(out.seconds == seconds && out.nanoseconds == nanoseconds, "timeout");
}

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
  auto out = Load<fuse_open_out>(EncodeOpen(open));
  Check(out.fh == open.fh, "fh");
  Check(out.open_flags == flags, "open-flags");
  Check(out.backing_id == id, "backing-id");
}

// Assumed: a block size, a fragment size and a longest name of 32 bits. They
// are longs in the kernel (include/linux/statfs.h:struct kstatfs), and FUSE has
// 32 bits for each: of a larger one the low 32 would go.
void CheckStatfs() {
  struct statvfs stats = {};
  stats.f_bsize = Any("bsize", kAny32);
  stats.f_frsize = Any("frsize", kAny32);
  stats.f_namemax = Any("namemax", kAny32);
  auto out = Load<fuse_statfs_out>(EncodeStatfs(stats));
  Check(out.st.bsize == stats.f_bsize && out.st.frsize == stats.f_frsize &&
            out.st.namelen == stats.f_namemax,
        "statfs");
}

void CheckCopied() {
  auto wide = static_cast<uint64_t>(CrucibleInt64("wide"));
  auto out =
      Load<fuse_copy_file_range_out>(EncodeCopied(CopyWidth::kWide, wide));
  Check(out.bytes_copied == wide, "wide");
  uint64_t narrow = Any("narrow", kNarrowCopyLimit);
  Check(Load<fuse_write_out>(EncodeCopied(CopyWidth::kNarrow, narrow)).size ==
            narrow,
        "narrow");
}

void CheckLockReply() {
  FileLock lock = {.start = static_cast<uint64_t>(CrucibleInt64("start")),
                   .end = static_cast<uint64_t>(CrucibleInt64("end")),
                   .type = static_cast<uint32_t>(Any("type", kAny32)),
                   .pid = static_cast<uint32_t>(Any("pid", kAny32))};
  fuse_file_lock held = Load<fuse_lk_out>(EncodeLock(lock)).lk;
  Check(held.start == lock.start && held.end == lock.end, "lock-range");
  Check(held.type == lock.type && held.pid == lock.pid, "lock-holder");
  Check(Load<fuse_lk_out>(EncodeLock(std::nullopt)).lk.type == F_UNLCK,
        "no-lock");
}

void CheckPoll() {
  auto events = static_cast<uint32_t>(Any("events", kAny32));
  Check(Load<fuse_poll_out>(EncodePoll(events)).revents == events, "events");
  auto handle = static_cast<uint64_t>(CrucibleInt64("kernel_handle"));
  auto wakeup = EncodePollWakeup(handle);
  auto header = Load<fuse_out_header>(wakeup);
  Check(header.len == wakeup.size() && header.error == FUSE_NOTIFY_POLL &&
            header.unique == 0,
        "wakeup-header");
  auto body = std::span<const char>(wakeup).subspan(sizeof(header));
  Check(Load<fuse_notify_poll_wakeup_out>(body).kh == handle, "wakeup-handle");
}

}  // namespace
}  // namespace dcfs

int main() {
  dcfs::CheckAttr();
  dcfs::CheckStatx();
  dcfs::CheckTimeout();
  dcfs::CheckOpen();
  dcfs::CheckStatfs();
  dcfs::CheckCopied();
  dcfs::CheckLockReply();
  dcfs::CheckPoll();
#ifdef VACUITY_ACCEPT
  dcfs::Check(false, "vacuity-accept");
#endif
#ifdef VACUITY_REFUSE
  dcfs::Check(false, "vacuity-refuse");
#endif
  return 0;
}
