// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The expectation of a decoded request: what each field must hold of the
// message's bytes, at the parts where the table's row of its opcode
// (row_shapes.h) has placed them. `check(condition, tag)` is the
// caller's: a disproof for the crux-llvm harnesses, a test failure for
// expectations_test (every build, the proofs' skipped ones too). Each request
// is bound whole: a field added to it fails the build here. This is the one
// text of what each field must hold, for the proofs and the native test alike:
// a field named wrongly the same way here and in the decoder passes both, and
// only the guests' real messages would show it. Whoever adds an opcode writes
// its CheckOp from the UAPI struct, not from fuse_wire.cc, and has it read.
#ifndef PROOFS_EXPECTATIONS_H_
#define PROOFS_EXPECTATIONS_H_

#include <linux/fuse.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <variant>

#include "absl/base/nullability.h"
#include "bedrock/span_of.h"
#include "fusewire/decoder_reference.h"
#include "fusewire/fuse_wire.h"

namespace dcfs {

constexpr size_t kHeader = sizeof(fuse_in_header);

// An opcode as a type, to pick the function that checks its request.
template <uint32_t op>
struct OpTag {};

constexpr int kFlags2Shift = 32;  // fuse_init_in::flags2 is the upper word
// Where `flags` lies in the 8 bytes of a SETXATTR's compat struct: after size.
constexpr size_t kSetxattrFlagsAt = sizeof(uint32_t);

// Every field of each UAPI struct fusewire reads, named once: a field added to
// one breaks the build here (its binding has one name too few), and each field
// no request holds is named `dropped_` with the reason beside it. A field that
// only some ops drop (a flag word's other bits; RELEASEDIR's lock_owner, which
// is of no lock) is read by the others and named plain.
template <typename... T>
void Used(const T &...) {}

// The fields of a struct that no request holds because each kernel leaves them
// 0: what NameEveryField of the struct returns, for `check` to hold to what the
// kernels say (zero_fields.h). The names are the struct's own, so a renamed
// field breaks the build.
template <auto... fields>
struct LeftOutAsZero {};

// The flag word of a struct whose bits the requests give one by one: `kField`,
// the bits that they give (`kGiven`), and those that none gives, for the reason
// beside it (`kDropped`). At() holds them to the bits that the kernels set
// (flag_words.h): a flag that a kernel begins to set fails the proof of each
// request with the struct, and so does a dropped one that no kernel sets any
// more. A word that a request gives whole (`flags`) has no such list: its check
// is of every bit.
template <typename T>
struct FlagWord {};
template <>
struct FlagWord<fuse_getattr_in> {
  static constexpr auto kField = &fuse_getattr_in::getattr_flags;
  static constexpr uint64_t kGiven = FUSE_GETATTR_FH;
  static constexpr uint64_t kDropped = 0;
};
template <>
struct FlagWord<fuse_statx_in> {
  static constexpr auto kField = &fuse_statx_in::getattr_flags;
  static constexpr uint64_t kGiven = FUSE_GETATTR_FH;
  static constexpr uint64_t kDropped = 0;
};
template <>
struct FlagWord<fuse_setattr_in> {
  static constexpr auto kField = &fuse_setattr_in::valid;
  static constexpr uint64_t kGiven =
      FATTR_MODE | FATTR_UID | FATTR_GID | FATTR_SIZE | FATTR_ATIME |
      FATTR_MTIME | FATTR_FH | FATTR_ATIME_NOW | FATTR_MTIME_NOW | FATTR_CTIME |
      FATTR_KILL_SUIDGID;
  // It says that lock_owner is set, which no request gives either.
  static constexpr uint64_t kDropped = FATTR_LOCKOWNER;
};
// TMPFILE does not give it: it is of a file that O_TRUNC empties, and a file
// without a name is always new.
template <>
struct FlagWord<fuse_create_in> {
  static constexpr auto kField = &fuse_create_in::open_flags;
  static constexpr uint64_t kGiven = FUSE_OPEN_KILL_SUIDGID;
  static constexpr uint64_t kDropped = 0;
};
// None: FUSE_OPEN_KILL_SUIDGID comes only with O_TRUNC, which the kernel keeps
// to itself unless FUSE_ATOMIC_O_TRUNC is granted.
template <>
struct FlagWord<fuse_open_in> {
  static constexpr auto kField = &fuse_open_in::open_flags;
  static constexpr uint64_t kGiven = 0;
  static constexpr uint64_t kDropped = 0;
};
template <>
struct FlagWord<fuse_read_in> {
  static constexpr auto kField = &fuse_read_in::read_flags;
  static constexpr uint64_t kGiven = 0;
  static constexpr uint64_t kDropped = FUSE_READ_LOCKOWNER;  // as SETATTR's
};
// RELEASEDIR gives neither: see NameEveryField.
template <>
struct FlagWord<fuse_release_in> {
  static constexpr auto kField = &fuse_release_in::release_flags;
  static constexpr uint64_t kGiven =
      FUSE_RELEASE_FLUSH | FUSE_RELEASE_FLOCK_UNLOCK;
  static constexpr uint64_t kDropped = 0;
};
template <>
struct FlagWord<fuse_fsync_in> {
  static constexpr auto kField = &fuse_fsync_in::fsync_flags;
  static constexpr uint64_t kGiven = FUSE_FSYNC_FDATASYNC;
  static constexpr uint64_t kDropped = 0;
};
template <>
struct FlagWord<fuse_lk_in> {
  static constexpr auto kField = &fuse_lk_in::lk_flags;
  static constexpr uint64_t kGiven = FUSE_LK_FLOCK;
  static constexpr uint64_t kDropped = 0;
};
template <>
struct FlagWord<fuse_write_in> {
  static constexpr auto kField = &fuse_write_in::write_flags;
  static constexpr uint64_t kGiven = FUSE_WRITE_CACHE | FUSE_WRITE_KILL_SUIDGID;
  static constexpr uint64_t kDropped = FUSE_WRITE_LOCKOWNER;  // as SETATTR's
};

inline auto NameEveryField(const fuse_init_in &fields) {
  const auto &[major, minor, max_readahead, flags, flags2, dropped_unused] =
      fields;  // dropped_unused: reserved
  Used(major, minor, max_readahead, flags, flags2, dropped_unused);
  return LeftOutAsZero<&fuse_init_in::unused>{};
}
inline void NameEveryField(const fuse_forget_in &fields) {
  const auto &[nlookup] = fields;
  Used(nlookup);
}
inline auto NameEveryField(const fuse_batch_forget_in &fields) {
  const auto &[count, dropped_dummy] = fields;  // dropped_dummy: padding
  Used(count, dropped_dummy);
  return LeftOutAsZero<&fuse_batch_forget_in::dummy>{};
}
inline void NameEveryField(const fuse_interrupt_in &fields) {
  const auto &[unique] = fields;
  Used(unique);
}
inline auto NameEveryField(const fuse_getattr_in &fields) {
  const auto &[getattr_flags, dropped_dummy, fh] = fields;  // dummy: padding
  Used(getattr_flags, dropped_dummy, fh);
  return LeftOutAsZero<&fuse_getattr_in::dummy>{};
}
inline auto NameEveryField(const fuse_statx_in &fields) {
  // reserved: padding.
  const auto &[getattr_flags, dropped_reserved, fh, sx_flags, sx_mask] = fields;
  Used(getattr_flags, dropped_reserved, fh, sx_flags, sx_mask);
  return LeftOutAsZero<&fuse_statx_in::reserved>{};
}
// dropped_lock_owner: whose locks do not refuse a truncate, where others'
// would: only mandatory locks do, and Linux has none since 5.15 (fs/locks.c).
inline auto NameEveryField(const fuse_setattr_in &fields) {
  const auto &[valid, dropped_padding, fh, size, dropped_lock_owner, atime,
               mtime, ctime, atimensec, mtimensec, ctimensec, mode,
               dropped_unused4, uid, gid, dropped_unused5] = fields;
  Used(valid, dropped_padding, fh, size, dropped_lock_owner, atime, mtime,
       ctime, atimensec, mtimensec, ctimensec, mode, dropped_unused4, uid, gid,
       dropped_unused5);
  Used(fields.lock_owner);
  return LeftOutAsZero<&fuse_setattr_in::padding, &fuse_setattr_in::unused4,
                       &fuse_setattr_in::unused5>{};
}
inline auto NameEveryField(const fuse_syncfs_in &fields) {
  const auto &[dropped_padding] = fields;
  Used(dropped_padding);
  return LeftOutAsZero<&fuse_syncfs_in::padding>{};
}
inline auto NameEveryField(const fuse_access_in &fields) {
  const auto &[mask, dropped_padding] = fields;  // padding
  Used(mask, dropped_padding);
  return LeftOutAsZero<&fuse_access_in::padding>{};
}
inline auto NameEveryField(const fuse_mknod_in &fields) {
  const auto &[mode, rdev, umask, dropped_padding] = fields;  // padding
  Used(mode, rdev, umask, dropped_padding);
  return LeftOutAsZero<&fuse_mknod_in::padding>{};
}
inline void NameEveryField(const fuse_mkdir_in &fields) {
  const auto &[mode, umask] = fields;
  Used(mode, umask);
}
inline void NameEveryField(const fuse_rename_in &fields) {
  const auto &[newdir] = fields;
  Used(newdir);
}
inline auto NameEveryField(const fuse_rename2_in &fields) {
  const auto &[newdir, flags, dropped_padding] = fields;  // padding
  Used(newdir, flags, dropped_padding);
  return LeftOutAsZero<&fuse_rename2_in::padding>{};
}
inline void NameEveryField(const fuse_link_in &fields) {
  const auto &[oldnodeid] = fields;
  Used(oldnodeid);
}
// Of TMPFILE `open_flags` is dropped (FlagWord).
inline void NameEveryField(const fuse_create_in &fields) {
  const auto &[flags, mode, umask, open_flags] = fields;
  Used(flags, mode, umask, open_flags);
}
// dropped_open_flags: no kernel sets a bit of it (FlagWord).
inline void NameEveryField(const fuse_open_in &fields) {
  const auto &[flags, dropped_open_flags] = fields;
  Used(flags, dropped_open_flags);
  Used(fields.open_flags);
}
// dropped_read_flags: its one flag says that lock_owner is set (FlagWord);
// dropped_lock_owner: as SETATTR's. Of READDIR and READDIRPLUS `flags` is
// dropped too: a directory's open flags change no reading of it, fusewire has
// them from OPENDIR (READ reads it).
inline auto NameEveryField(const fuse_read_in &fields) {
  const auto &[fh, offset, size, dropped_read_flags, dropped_lock_owner, flags,
               dropped_padding] = fields;
  Used(fh, offset, size, dropped_read_flags, dropped_lock_owner, flags,
       dropped_padding);
  Used(fields.read_flags, fields.lock_owner);
  return LeftOutAsZero<&fuse_read_in::padding>{};
}
// Of RELEASEDIR `release_flags` and `lock_owner` are dropped: the one the
// kernel sets is of an flock(2) the server keeps, and lock_owner is that
// flock's owner. The kernel keeps those of a directory itself
// (fs/fuse/dir.c:fuse_dir_operations has no flock, Linux v7.3.9). RELEASE
// reads both.
inline void NameEveryField(const fuse_release_in &fields) {
  const auto &[fh, flags, release_flags, lock_owner] = fields;
  Used(fh, flags, release_flags, lock_owner);
}
inline auto NameEveryField(const fuse_fsync_in &fields) {
  const auto &[fh, fsync_flags, dropped_padding] = fields;  // padding
  Used(fh, fsync_flags, dropped_padding);
  return LeftOutAsZero<&fuse_fsync_in::padding>{};
}
inline void NameEveryField(const fuse_file_lock &fields) {
  const auto &[start, end, type, pid] = fields;
  Used(start, end, type, pid);
}
inline auto NameEveryField(const fuse_lk_in &fields) {
  const auto &[fh, owner, lk, lk_flags, dropped_padding] = fields;  // padding
  Used(fh, owner, lk, lk_flags, dropped_padding);
  return LeftOutAsZero<&fuse_lk_in::padding>{};
}
inline void NameEveryField(const fuse_poll_in &fields) {
  const auto &[fh, kh, flags, events] = fields;
  Used(fh, kh, flags, events);
}
inline auto NameEveryField(const fuse_flush_in &fields) {
  const auto &[fh, dropped_unused, dropped_padding, lock_owner] = fields;
  Used(fh, dropped_unused, dropped_padding, lock_owner);
  return LeftOutAsZero<&fuse_flush_in::unused, &fuse_flush_in::padding>{};
}
// dropped_lock_owner: as SETATTR's.
inline auto NameEveryField(const fuse_write_in &fields) {
  const auto &[fh, offset, size, write_flags, dropped_lock_owner, flags,
               dropped_padding] = fields;
  Used(fh, offset, size, write_flags, dropped_lock_owner, flags,
       dropped_padding);
  Used(fields.lock_owner);
  return LeftOutAsZero<&fuse_write_in::padding>{};
}
inline void NameEveryField(const fuse_ioctl_in &fields) {
  const auto &[fh, flags, cmd, arg, in_size, out_size] = fields;
  Used(fh, flags, cmd, arg, in_size, out_size);
}
inline auto NameEveryField(const fuse_fallocate_in &fields) {
  const auto &[fh, offset, length, mode, dropped_padding] = fields;  // padding
  Used(fh, offset, length, mode, dropped_padding);
  return LeftOutAsZero<&fuse_fallocate_in::padding>{};
}
inline auto NameEveryField(const fuse_lseek_in &fields) {
  const auto &[fh, offset, whence, dropped_padding] = fields;  // padding
  Used(fh, offset, whence, dropped_padding);
  return LeftOutAsZero<&fuse_lseek_in::padding>{};
}
inline void NameEveryField(const fuse_copy_file_range_in &fields) {
  const auto &[fh_in, off_in, nodeid_out, fh_out, off_out, len, flags] = fields;
  Used(fh_in, off_in, nodeid_out, fh_out, off_out, len, flags);
}
inline auto NameEveryField(const fuse_getxattr_in &fields) {
  const auto &[size, dropped_padding] = fields;  // padding
  Used(size, dropped_padding);
  return LeftOutAsZero<&fuse_getxattr_in::padding>{};
}

// The bytes of `bytes` at `offset` as a T. A UAPI struct is read whole, with
// every field named above.
template <typename T, typename Checker>
T At(Checker check, std::span<const char> bytes, size_t offset) {
  T value = Load<T>(bytes.subspan(offset));
  if constexpr (requires { NameEveryField(value); }) {
    if constexpr (std::is_void_v<decltype(NameEveryField(value))>) {
      NameEveryField(value);
    } else {
      check.EachIsZero(NameEveryField(value));
    }
  }
  if constexpr (requires { FlagWord<T>::kField; }) {
    check.template HasTheBits<FlagWord<T>::kField>(FlagWord<T>::kGiven,
                                                   FlagWord<T>::kDropped);
  }
  return value;
}

// The address of bytes[offset].
inline const void *absl_nonnull Where(std::span<const char> bytes,
                                      size_t offset) {
  return bytes.subspan(offset).data();
}

// The decoded header against the message's: every field of it.
template <typename Checker>
void CheckHeaderWith(Checker check, const RequestHeader &decoded,
                     std::span<const char> message) {
  auto header = Load<fuse_in_header>(message);
  Used(header.padding);  // by name: a renamed field breaks the build
  const auto &[opcode, unique, nodeid, uid, gid, pid] = decoded;
  check(opcode == header.opcode, "header.opcode");
  check(unique == header.unique, "header.unique");
  check(nodeid == header.nodeid, "header.nodeid");
  check(uid == header.uid, "header.uid");
  check(gid == header.gid, "header.gid");
  check(pid == header.pid, "header.pid");
}

// The name of a part of the request that is a view into the message.
template <typename Checker>
void CheckName(Checker check, std::string_view name, std::span<const char> args,
               const RowPart &part, std::string_view what) {
  check(name.data() == Where(args, part.offset), what);
  check(name.size() == part.size, what);
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_INIT>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<InitRequest>(&body);
  check(r != nullptr, "type");
  const auto &[offer] = *r;
  const auto &[major, minor, max_readahead, flags] = offer;
  auto in = At<fuse_init_in>(check, args, layout[0].offset);
  uint64_t joined = in.flags;
  if ((in.flags & FUSE_INIT_EXT) != 0) {
    joined |= static_cast<uint64_t>(in.flags2) << kFlags2Shift;
  }
  check(major == in.major, "major");
  check(minor == in.minor, "minor");
  check(max_readahead == in.max_readahead, "max_readahead");
  check(flags == joined, "flags");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_DESTROY>, const RequestBody &body,
             std::span<const char>, const RowLayout &) {
  static_assert(std::is_empty_v<DestroyRequest>);
  check(std::holds_alternative<DestroyRequest>(body), "type");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_FORGET>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<ForgetRequest>(&body);
  check(r != nullptr, "type");
  const auto &[nlookup] = *r;
  check(nlookup == At<fuse_forget_in>(check, args, layout[0].offset).nlookup,
        "nlookup");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_BATCH_FORGET>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<BatchForgetRequest>(&body);
  check(r != nullptr, "type");
  const auto &[forgets] = *r;
  check(forgets.size() ==
            At<fuse_batch_forget_in>(check, args, layout[0].offset).count,
        "count");
  check(forgets.size() * sizeof(fuse_forget_one) == layout[1].size, "count");
  // Each byte of the array where the wire has it, and so each field: a
  // ForgetOne is laid out as the wire's struct. (By bytes, not by fields, for
  // the tool: it is slow to see that a field of the i-th is 16 * i bytes in.)
  static_assert(sizeof(ForgetOne) == sizeof(fuse_forget_one));
  static_assert(offsetof(ForgetOne, nodeid) ==
                offsetof(fuse_forget_one, nodeid));
  static_assert(offsetof(ForgetOne, nlookup) ==
                offsetof(fuse_forget_one, nlookup));
  std::span<const char> bytes =
      SpanOf(reinterpret_cast<const char *>(forgets.data()),
             forgets.size() * sizeof(ForgetOne));
  check.ForEach(bytes.size(), [&](size_t i) {
    check(bytes[i] == args[layout[1].offset + i], "forgets");
  });
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_INTERRUPT>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<InterruptRequest>(&body);
  check(r != nullptr, "type");
  const auto &[target] = *r;
  check(target == At<fuse_interrupt_in>(check, args, layout[0].offset).unique,
        "target");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_GETATTR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<GetattrRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh] = *r;
  auto in = At<fuse_getattr_in>(check, args, layout[0].offset);
  check(fh.has_value() == ((in.getattr_flags & FUSE_GETATTR_FH) != 0),
        "fh present");
  if (fh.has_value()) check(*fh == in.fh, "fh");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_STATX>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<StatxRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, flags, mask] = *r;
  auto in = At<fuse_statx_in>(check, args, layout[0].offset);
  check(fh.has_value() == ((in.getattr_flags & FUSE_GETATTR_FH) != 0),
        "fh present");
  if (fh.has_value()) check(*fh == in.fh, "fh");
  check(flags == in.sx_flags, "flags");
  check(mask == in.sx_mask, "mask");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_SETATTR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  // The valid bits the request names one by one, and the two it does not
  // ask a change by (FATTR_FH is the handle, FATTR_LOCKOWNER is dropped).
  constexpr uint32_t kNamed = FATTR_MODE | FATTR_UID | FATTR_GID | FATTR_SIZE |
                              FATTR_ATIME | FATTR_MTIME | FATTR_ATIME_NOW |
                              FATTR_MTIME_NOW | FATTR_CTIME |
                              FATTR_KILL_SUIDGID;
  constexpr uint32_t kNoChange = FATTR_FH | FATTR_LOCKOWNER;
  const auto *r = std::get_if<SetattrRequest>(&body);
  check(r != nullptr, "type");
  const auto &[changes, fh, mode, uid, gid, size, atime, atimensec, mtime,
               mtimensec, ctime, ctimensec] = *r;
  const auto &[c_mode, c_uid, c_gid, c_size, c_atime, c_mtime, c_atime_now,
               c_mtime_now, c_ctime, c_kill_suidgid, c_unnamed_bits] = changes;
  auto in = At<fuse_setattr_in>(check, args, layout[0].offset);
  check(c_mode == ((in.valid & FATTR_MODE) != 0), "changes.mode");
  check(c_uid == ((in.valid & FATTR_UID) != 0), "changes.uid");
  check(c_gid == ((in.valid & FATTR_GID) != 0), "changes.gid");
  check(c_size == ((in.valid & FATTR_SIZE) != 0), "changes.size");
  check(c_atime == ((in.valid & FATTR_ATIME) != 0), "changes.atime");
  check(c_mtime == ((in.valid & FATTR_MTIME) != 0), "changes.mtime");
  check(c_atime_now == ((in.valid & FATTR_ATIME_NOW) != 0),
        "changes.atime_now");
  check(c_mtime_now == ((in.valid & FATTR_MTIME_NOW) != 0),
        "changes.mtime_now");
  check(c_ctime == ((in.valid & FATTR_CTIME) != 0), "changes.ctime");
  check(c_kill_suidgid == ((in.valid & FATTR_KILL_SUIDGID) != 0),
        "changes.kill_suidgid");
  check(c_unnamed_bits == ((in.valid & ~(kNamed | kNoChange)) != 0),
        "changes.unnamed_bits");
  check(fh.has_value() == ((in.valid & FATTR_FH) != 0), "fh present");
  if (fh.has_value()) check(*fh == in.fh, "fh");
  check(mode == in.mode, "mode");
  check(uid == in.uid, "uid");
  check(gid == in.gid, "gid");
  check(size == in.size, "size");
  check(atime == in.atime, "atime");
  check(atimensec == in.atimensec, "atimensec");
  check(mtime == in.mtime, "mtime");
  check(mtimensec == in.mtimensec, "mtimensec");
  check(ctime == in.ctime, "ctime");
  check(ctimensec == in.ctimensec, "ctimensec");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_READLINK>, const RequestBody &body,
             std::span<const char>, const RowLayout &) {
  static_assert(std::is_empty_v<ReadlinkRequest>);
  check(std::holds_alternative<ReadlinkRequest>(body), "type");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_STATFS>, const RequestBody &body,
             std::span<const char>, const RowLayout &) {
  static_assert(std::is_empty_v<StatfsRequest>);
  check(std::holds_alternative<StatfsRequest>(body), "type");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_SYNCFS>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  static_assert(std::is_empty_v<SyncfsRequest>);
  At<fuse_syncfs_in>(check, args, layout[0].offset);
  check(std::holds_alternative<SyncfsRequest>(body), "type");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_ACCESS>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<AccessRequest>(&body);
  check(r != nullptr, "type");
  const auto &[mask] = *r;
  check(mask == At<fuse_access_in>(check, args, layout[0].offset).mask, "mask");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_LOOKUP>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<LookupRequest>(&body);
  check(r != nullptr, "type");
  const auto &[name] = *r;
  CheckName(check, name, args, layout[0], "name");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_UNLINK>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<UnlinkRequest>(&body);
  check(r != nullptr, "type");
  const auto &[name] = *r;
  CheckName(check, name, args, layout[0], "name");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_RMDIR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<RmdirRequest>(&body);
  check(r != nullptr, "type");
  const auto &[name] = *r;
  CheckName(check, name, args, layout[0], "name");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_REMOVEXATTR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<RemovexattrRequest>(&body);
  check(r != nullptr, "type");
  const auto &[name] = *r;
  CheckName(check, name, args, layout[0], "name");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_SYMLINK>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<SymlinkRequest>(&body);
  check(r != nullptr, "type");
  const auto &[name, target] = *r;
  CheckName(check, name, args, layout[0], "name");
  CheckName(check, target, args, layout[1], "target");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_MKNOD>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<MknodRequest>(&body);
  check(r != nullptr, "type");
  const auto &[name, mode, rdev, umask] = *r;
  auto in = At<fuse_mknod_in>(check, args, layout[0].offset);
  check(mode == in.mode, "mode");
  check(rdev == in.rdev, "rdev");
  check(umask == in.umask, "umask");
  CheckName(check, name, args, layout[1], "name");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_MKDIR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<MkdirRequest>(&body);
  check(r != nullptr, "type");
  const auto &[name, mode, umask] = *r;
  auto in = At<fuse_mkdir_in>(check, args, layout[0].offset);
  check(mode == in.mode, "mode");
  check(umask == in.umask, "umask");
  CheckName(check, name, args, layout[1], "name");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_RENAME>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<RenameRequest>(&body);
  check(r != nullptr, "type");
  const auto &[newdir, flags, oldname, newname] = *r;
  check(newdir == At<fuse_rename_in>(check, args, layout[0].offset).newdir,
        "newdir");
  check(flags == 0, "flags");
  CheckName(check, oldname, args, layout[1], "oldname");
  CheckName(check, newname, args, layout[2], "newname");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_RENAME2>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<RenameRequest>(&body);
  check(r != nullptr, "type");
  const auto &[newdir, flags, oldname, newname] = *r;
  auto in = At<fuse_rename2_in>(check, args, layout[0].offset);
  check(newdir == in.newdir, "newdir");
  check(flags == in.flags, "flags");
  CheckName(check, oldname, args, layout[1], "oldname");
  CheckName(check, newname, args, layout[2], "newname");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_LINK>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<LinkRequest>(&body);
  check(r != nullptr, "type");
  const auto &[oldnodeid, newname] = *r;
  check(oldnodeid == At<fuse_link_in>(check, args, layout[0].offset).oldnodeid,
        "oldnodeid");
  CheckName(check, newname, args, layout[1], "newname");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_CREATE>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<CreateRequest>(&body);
  check(r != nullptr, "type");
  const auto &[name, flags, mode, umask, kill_suidgid] = *r;
  auto in = At<fuse_create_in>(check, args, layout[0].offset);
  check(flags == in.flags, "flags");
  check(mode == in.mode, "mode");
  check(umask == in.umask, "umask");
  check(kill_suidgid == ((in.open_flags & FUSE_OPEN_KILL_SUIDGID) != 0),
        "kill_suidgid");
  CheckName(check, name, args, layout[1], "name");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_TMPFILE>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  // The name the kernel sends too means nothing for a file with no name.
  const auto *r = std::get_if<TmpfileRequest>(&body);
  check(r != nullptr, "type");
  const auto &[flags, mode, umask] = *r;
  auto in = At<fuse_create_in>(check, args, layout[0].offset);
  check(flags == in.flags, "flags");
  check(mode == in.mode, "mode");
  check(umask == in.umask, "umask");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_OPEN>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<OpenRequest>(&body);
  check(r != nullptr, "type");
  const auto &[flags] = *r;
  check(flags == At<fuse_open_in>(check, args, layout[0].offset).flags,
        "flags");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_OPENDIR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<OpendirRequest>(&body);
  check(r != nullptr, "type");
  const auto &[flags] = *r;
  check(flags == At<fuse_open_in>(check, args, layout[0].offset).flags,
        "flags");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_READ>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<ReadRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, offset, size, flags] = *r;
  auto in = At<fuse_read_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(offset == in.offset, "offset");
  check(size == in.size, "size");
  check(flags == in.flags, "flags");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_READDIR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<ReaddirRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, offset, size] = *r;
  auto in = At<fuse_read_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(offset == in.offset, "offset");
  check(size == in.size, "size");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_READDIRPLUS>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<ReaddirplusRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, offset, size] = *r;
  auto in = At<fuse_read_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(offset == in.offset, "offset");
  check(size == in.size, "size");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_RELEASE>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<ReleaseRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, flags, flush, flock_unlock, lock_owner] = *r;
  auto in = At<fuse_release_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(flags == in.flags, "flags");
  check(flush == ((in.release_flags & FUSE_RELEASE_FLUSH) != 0), "flush");
  check(flock_unlock == ((in.release_flags & FUSE_RELEASE_FLOCK_UNLOCK) != 0),
        "flock_unlock");
  check(lock_owner == in.lock_owner, "lock_owner");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_RELEASEDIR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<ReleasedirRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, flags] = *r;
  auto in = At<fuse_release_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(flags == in.flags, "flags");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_FSYNC>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<FsyncRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, datasync] = *r;
  auto in = At<fuse_fsync_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(datasync == ((in.fsync_flags & FUSE_FSYNC_FDATASYNC) != 0), "datasync");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_FSYNCDIR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<FsyncdirRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, datasync] = *r;
  auto in = At<fuse_fsync_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(datasync == ((in.fsync_flags & FUSE_FSYNC_FDATASYNC) != 0), "datasync");
}

template <typename Checker>
void CheckLock(Checker check, const FileLock &lock, const fuse_file_lock &in) {
  const auto &[start, end, type, pid] = lock;
  check(start == in.start, "lock.start");
  check(end == in.end, "lock.end");
  check(type == in.type, "lock.type");
  check(pid == in.pid, "lock.pid");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_GETLK>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<GetlkRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, owner, lock] = *r;
  auto in = At<fuse_lk_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(owner == in.owner, "owner");
  CheckLock(check, lock, in.lk);
}

template <typename Checker>
void CheckSetlk(Checker check, const RequestBody &body, const fuse_lk_in &in,
                bool waits) {
  const auto *r = std::get_if<SetlkRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, owner, lock, flock, wait] = *r;
  check(fh == in.fh, "fh");
  check(owner == in.owner, "owner");
  CheckLock(check, lock, in.lk);
  check(flock == ((in.lk_flags & FUSE_LK_FLOCK) != 0), "flock");
  check(wait == waits, "wait");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_SETLK>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  CheckSetlk(check, body, At<fuse_lk_in>(check, args, layout[0].offset), false);
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_SETLKW>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  CheckSetlk(check, body, At<fuse_lk_in>(check, args, layout[0].offset), true);
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_POLL>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<PollRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, kernel_handle, events, waits] = *r;
  auto in = At<fuse_poll_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(kernel_handle == in.kh, "kernel_handle");
  check(events == in.events, "events");
  check(waits == ((in.flags & FUSE_POLL_SCHEDULE_NOTIFY) != 0), "waits");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_FLUSH>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<FlushRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, lock_owner] = *r;
  auto in = At<fuse_flush_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(lock_owner == in.lock_owner, "lock_owner");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_WRITE>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<WriteRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, offset, data, flags, cache, kill_suidgid] = *r;
  auto in = At<fuse_write_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(offset == in.offset, "offset");
  check(flags == in.flags, "flags");
  check(cache == ((in.write_flags & FUSE_WRITE_CACHE) != 0), "cache");
  check(kill_suidgid == ((in.write_flags & FUSE_WRITE_KILL_SUIDGID) != 0),
        "kill_suidgid");
  check(data.data() == Where(args, layout[1].offset), "data");
  check(data.size() == layout[1].size, "data");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_IOCTL>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<FuseIoctlRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, flags, cmd, arg, in_bytes, out_size] = *r;
  auto in = At<fuse_ioctl_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(flags == in.flags, "flags");
  check(cmd == in.cmd, "cmd");
  check(arg == in.arg, "arg");
  check(out_size == in.out_size, "out_size");
  check(in_bytes.data() == Where(args, layout[1].offset), "in");
  check(in_bytes.size() == layout[1].size, "in");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_FALLOCATE>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<FallocateRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, offset, length, mode] = *r;
  auto in = At<fuse_fallocate_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(offset == in.offset, "offset");
  check(length == in.length, "length");
  check(mode == in.mode, "mode");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_LSEEK>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<LseekRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh, offset, whence] = *r;
  auto in = At<fuse_lseek_in>(check, args, layout[0].offset);
  check(fh == in.fh, "fh");
  check(std::bit_cast<uint64_t>(offset) == std::bit_cast<uint64_t>(in.offset),
        "offset");
  check(whence == in.whence, "whence");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_GETXATTR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<GetxattrRequest>(&body);
  check(r != nullptr, "type");
  const auto &[name, size] = *r;
  check(size == At<fuse_getxattr_in>(check, args, layout[0].offset).size,
        "size");
  CheckName(check, name, args, layout[1], "name");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_LISTXATTR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<ListxattrRequest>(&body);
  check(r != nullptr, "type");
  const auto &[size] = *r;
  check(size == At<fuse_getxattr_in>(check, args, layout[0].offset).size,
        "size");
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_SETXATTR>, const RequestBody &body,
             std::span<const char> args, const RowLayout &layout) {
  const auto *r = std::get_if<SetxattrRequest>(&body);
  check(r != nullptr, "type");
  const auto &[name, value, flags] = *r;
  check(flags == At<uint32_t>(check, args, layout[0].offset + kSetxattrFlagsAt),
        "flags");
  CheckName(check, name, args, layout[1], "name");
  check(value.data() == Where(args, layout[2].offset), "value");
  check(value.size() == layout[2].size, "value");
}

// COPY_FILE_RANGE's length is clamped in the narrow form, and the wide form
// (COPY_FILE_RANGE_64) is the length as it is.
template <typename Checker>
void CheckCopy(Checker check, bool wide, const RequestBody &body,
               std::span<const char> args, const RowLayout &layout) {
  // The narrow form's length is clamped to a page short of 4 GiB.
  constexpr uint64_t kClampOfANarrowCopy = 0xfffff000;
  const auto *r = std::get_if<CopyFileRangeRequest>(&body);
  check(r != nullptr, "type");
  const auto &[fh_in, off_in, nodeid_out, fh_out, off_out, length, flags,
               width] = *r;
  auto in = At<fuse_copy_file_range_in>(check, args, layout[0].offset);
  check(fh_in == in.fh_in, "fh_in");
  check(std::bit_cast<uint64_t>(off_in) == std::bit_cast<uint64_t>(in.off_in),
        "off_in");
  check(nodeid_out == in.nodeid_out, "nodeid_out");
  check(fh_out == in.fh_out, "fh_out");
  check(std::bit_cast<uint64_t>(off_out) == std::bit_cast<uint64_t>(in.off_out),
        "off_out");
  check(flags == in.flags, "flags");
  if (!wide) {
    check(
        length == (in.len < kClampOfANarrowCopy ? in.len : kClampOfANarrowCopy),
        "length");
    check(width == CopyWidth::kNarrow, "width");
  } else {
    check(length == in.len, "length");
    check(width == CopyWidth::kWide, "width");
  }
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_COPY_FILE_RANGE>,
             const RequestBody &body, std::span<const char> args,
             const RowLayout &layout) {
  CheckCopy(check, false, body, args, layout);
}

template <typename Checker>
void CheckOp(Checker check, OpTag<FUSE_COPY_FILE_RANGE_64>,
             const RequestBody &body, std::span<const char> args,
             const RowLayout &layout) {
  CheckCopy(check, true, body, args, layout);
}

// The decoded request of opcode `op` against the bytes of the arguments at the
// parts the row placed. An opcode with a row and no CheckOp above does not
// compile: it would compare nothing.
template <uint32_t op, typename Checker>
void CheckFields(Checker check, const RequestBody &body,
                 std::span<const char> args, const RowLayout &layout) {
  CheckOp(check, OpTag<op>{}, body, args, layout);
}

}  // namespace dcfs

#endif  // PROOFS_EXPECTATIONS_H_
