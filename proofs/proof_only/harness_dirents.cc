// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// crux-llvm harness for the answer to READDIR, and with PLUS to READDIRPLUS: a
// name of any length is appended exactly where it fits, as the record that
// fs/fuse/readdir.c:parse_dirfile and parse_dirplusfile step over (Linux v6.12,
// v6.18 and v7.3-rc7), and no other byte of the buffer is touched.
//
// By induction over the entries: the writer keeps only the rest of the buffer
// and the number of bytes before it. The proof starts from any such state and
// ends in the state behind the entry, so it holds of the next entry too. A new
// writer is in the state of no entries. What is trusted, main() says.
#include <linux/fuse.h>
#include <sys/stat.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <span>
#include <string_view>

#include "bedrock/proof/crucible.h"
#include "bedrock/span_of.h"
#include "fusewire/fuse_wire.h"
#include "proofs/harness_common.h"
#ifdef PLUS
#include <sys/types.h>

#include <utility>

#include "absl/time/time.h"
#endif

namespace dcfs {
namespace {

constexpr int kTypeShift = 12;   // of S_IFMT, to a DT_ value
constexpr uint32_t kTypes = 15;  // the largest DT_ value of four bits
#ifdef PLUS
constexpr size_t kBeforeDirent = sizeof(fuse_entry_out);
#else
constexpr size_t kBeforeDirent = 0;
#endif
constexpr size_t kBeforeName = kBeforeDirent + FUSE_NAME_OFFSET;

// Any length of a name that a record can say: fuse_dirent::namelen has 32 bits.
// (A kernel takes far shorter names alone, FUSE_NAME_MAX.)
size_t AnyNameLength() {
  return static_cast<uint32_t>(CrucibleInt64("length"));
}

#ifdef PLUS
uint32_t Any32(std::string_view what) {
  return static_cast<uint32_t>(CrucibleInt64(what.data()));
}

// What is less than a second.
constexpr size_t kLargestNanoseconds = 999'999'999;

timespec AnyTime() {
  size_t nanoseconds = AnySize("nanoseconds");
  Assume(nanoseconds <= kLargestNanoseconds);
  return {.tv_sec = CrucibleInt64("seconds"),
          .tv_nsec = static_cast<int64_t>(nanoseconds)};
}

// All that the wire has of an object's attributes, each of any value its field
// there takes: a device number, a link count and a block size of 32 bits.
struct stat AnyAttributes() {
  struct stat st = {};
  st.st_ino = static_cast<ino_t>(CrucibleInt64("ino"));
  st.st_mode = Any32("mode");
  st.st_nlink = Any32("nlink");
  st.st_uid = Any32("uid");
  st.st_gid = Any32("gid");
  st.st_rdev = Any32("rdev");
  st.st_size = CrucibleInt64("size");
  st.st_blksize = Any32("blksize");
  st.st_blocks = CrucibleInt64("blocks");
  st.st_atim = AnyTime();
  st.st_mtim = AnyTime();
  st.st_ctim = AnyTime();
  return st;
}

// Two timeouts, which differ in their seconds and in their nanoseconds. What
// the wire has of any is ToWireTimeout's.
constexpr absl::Duration kEntryTimeout = absl::Nanoseconds(2'000'000'003);
constexpr absl::Duration kAttrTimeout = absl::Nanoseconds(5'000'000'007);

void CheckTimeout(uint64_t seconds, uint32_t nanoseconds, absl::Duration want) {
  Check(absl::Seconds(static_cast<int64_t>(seconds)) +
                absl::Nanoseconds(static_cast<int64_t>(nanoseconds)) ==
            want,
        "timeout");
}

void CheckTime(uint64_t seconds, uint32_t nanoseconds, const timespec &want) {
  Check(seconds == static_cast<uint64_t>(want.tv_sec), "seconds");
  Check(std::cmp_equal(nanoseconds, want.tv_nsec), "nanoseconds");
}

// (A check for each field: the tool takes both ways of each && of one.)
void CheckAttributes(const fuse_attr &attr, const struct stat &want) {
  Check(attr.ino == want.st_ino, "attr-ino");
  Check(attr.mode == want.st_mode, "mode");
  Check(attr.nlink == want.st_nlink, "nlink");
  Check(attr.uid == want.st_uid, "uid");
  Check(attr.gid == want.st_gid, "gid");
  Check(attr.rdev == want.st_rdev, "rdev");
  Check(attr.size == static_cast<uint64_t>(want.st_size), "size");
  Check(std::cmp_equal(attr.blksize, want.st_blksize), "blksize");
  Check(attr.blocks == static_cast<uint64_t>(want.st_blocks), "blocks");
  Check(attr.flags == 0, "flags");
  CheckTime(attr.atime, attr.atimensec, want.st_atim);
  CheckTime(attr.mtime, attr.mtimensec, want.st_mtim);
  CheckTime(attr.ctime, attr.ctimensec, want.st_ctim);
}
#endif

struct Entry {
  size_t length = AnyNameLength();
  AnyBytes bytes = AnyBytes(length);
  uint64_t next = static_cast<uint64_t>(CrucibleInt64("next"));
#ifdef PLUS
  uint64_t nodeid = static_cast<uint64_t>(CrucibleInt64("nodeid"));
  uint64_t generation = static_cast<uint64_t>(CrucibleInt64("generation"));
  struct stat attributes = AnyAttributes();
  uint64_t ino = attributes.st_ino;
  mode_t mode = attributes.st_mode;
#else
  uint64_t ino = static_cast<uint64_t>(CrucibleInt64("ino"));
  mode_t mode = static_cast<mode_t>(CrucibleInt64("mode"));
#endif

  std::string_view name() const { return {bytes.bytes().data(), length}; }
  size_t record() const { return FUSE_DIRENT_ALIGN(kBeforeName + length); }

  bool AppendTo(DirentWriter &writer) const {
#ifdef PLUS
    return writer.AddPlus(name(),
                          {.nodeid = nodeid,
                           .generation = generation,
                           .attr = attributes,
                           .entry_timeout = kEntryTimeout,
                           .attr_timeout = kAttrTimeout},
                          next);
#else
    return writer.Add(name(), ino, mode, next);
#endif
  }

  // `record` is this entry, as the kernel reads one.
  void CheckRecord(std::span<const char> record) const {
#ifdef PLUS
    auto entry = Load<fuse_entry_out>(record);
    Check(entry.nodeid == nodeid, "nodeid");
    Check(entry.generation == generation, "generation");
    CheckTimeout(entry.entry_valid, entry.entry_valid_nsec, kEntryTimeout);
    CheckTimeout(entry.attr_valid, entry.attr_valid_nsec, kAttrTimeout);
    CheckAttributes(entry.attr, attributes);
#endif
    auto dirent = Load<fuse_dirent>(record.subspan(kBeforeDirent));
    Check(dirent.ino == ino, "ino");
    Check(dirent.off == next, "off");
    Check(dirent.namelen == length, "namelen");
    Check(dirent.type == ((mode >> kTypeShift) & kTypes), "type");
    // Any one byte behind the header, and so each.
    size_t i = AnySize("i");
    if (i >= record.size() - kBeforeName) return;
    Check(record[kBeforeName + i] == (i < length ? name()[i] : '\0'),
          "name-and-padding");
  }
};

// What a DirentWriter is made of. (The compiler checks the size of it, by
// bit_cast; main() and the proof, that each member is where it is here.)
struct WriterState {
  std::span<char> rest;  // the buffer behind the entries before
  size_t used;           // their bytes
};

}  // namespace
}  // namespace dcfs

int main() {
  // Trusted, not proved: that the names of a READDIR are the backing's (none
  // empty, with a slash or a NUL in it), and that the reply is the first size()
  // bytes. Those of a READDIRPLUS the server has checked (harness_name.cc).
  size_t room = dcfs::AnySize("room");
  size_t used = dcfs::AnySize("used");
  dcfs::Entry entry;
  bool fits = entry.record() <= room;
  size_t size = fits ? entry.record() : 0;

  // There is memory for the entry alone: the tool finds a read or write of any
  // other byte of the buffer. (It is there also if the buffer has no room for
  // it, which the checks then find, and not the tool as an error of memory.)
  dcfs::AnyBytes record(entry.record());
  size_t any = dcfs::AnySize("any");
  dcfs::Assume(any < entry.record());
  char before = record.bytes()[any];
  std::span<char> rest = dcfs::SpanOf(record.writable().data(), room);
  auto fresh = std::bit_cast<dcfs::WriterState>(dcfs::DirentWriter(rest));
  dcfs::Check(fresh.rest.data() == rest.data(), "first-rest");
  dcfs::Check(fresh.rest.size() == room, "first-room");
  dcfs::Check(fresh.used == 0, "first-size");

  auto writer = std::bit_cast<dcfs::DirentWriter>(
      dcfs::WriterState{.rest = rest, .used = used});
  dcfs::Check(writer.size() == used, "used");
  bool added = entry.AppendTo(writer);
  dcfs::Check(added == fits, "fits");
  dcfs::Check(writer.size() == used + size, "size");
  // Where the next entry goes, and the room for it.
  auto after = std::bit_cast<dcfs::WriterState>(writer);
  dcfs::Check(after.rest.data() == rest.subspan(size).data(), "rest");
  dcfs::Check(after.rest.size() == room - size, "room");
  if (added) {
    entry.CheckRecord(record.bytes());
  } else {
    // Any one byte, and so each.
    dcfs::Check(record.bytes()[any] == before, "untouched");
  }
#ifdef VACUITY_ACCEPT
  dcfs::Check(!added, "vacuity-accept");
#endif
#ifdef VACUITY_REFUSE
  dcfs::Check(added, "vacuity-refuse");
#endif
  return 0;
}
