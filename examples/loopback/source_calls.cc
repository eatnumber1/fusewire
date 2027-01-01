// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/loopback/source_calls.h"

#include <fcntl.h>
#include <linux/capability.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/blocking.h"
#include "bedrock/dirents.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "examples/loopback/source_nodes.h"
#include "fusewire/fuse_wire.h"

namespace loopback {
namespace {

namespace syscalls = ::bedrock::syscalls;
using ::bedrock::DirFd;
using ::bedrock::FileDescriptor;
using ::bedrock::ProcFdPath;
using ::dcfs::RequestHeader;

// Runs `create` with the caller's umask, user and group, so that what it makes
// belongs to the caller. The kernel has checked the caller's permission already
// (default_permissions), so the capabilities that a change of the user takes
// away are taken back; but for CAP_FSETID with `kill_suidgid`, without which
// the source's kernel takes setuid and setgid from a file that `create`
// empties. All of this is of the thread alone: each thread of the pool has a
// umask of its own.
template <typename Create>
auto AsCaller(const RequestHeader &caller, mode_t umask, bool kill_suidgid,
              Create create) -> decltype(create()) {
  ASSIGN_OR_RETURN(syscalls::CapabilitySets sets, syscalls::capget());
  // The change back to root's user gives CAP_FSETID back only to who had
  // another one.
  absl::Cleanup restore_sets = [&sets, kill_suidgid] {
    if (!kill_suidgid) return;
    bedrock::LogIfFailed(syscalls::capset(sets), "root's capabilities");
  };
  // Left to the source's file system, which applies it only where there is no
  // default ACL.
  syscalls::umask(umask);
  RETURN_IF_ERROR(syscalls::setfsgid(caller.gid));
  absl::Cleanup restore_group = [] {
    bedrock::LogIfFailed(syscalls::setfsgid(0), "root's group for file access");
  };
  RETURN_IF_ERROR(syscalls::setfsuid(caller.uid));
  absl::Cleanup restore_user = [] {
    bedrock::LogIfFailed(syscalls::setfsuid(0), "root's user for file access");
  };
  syscalls::CapabilitySets for_create = sets;
  if (kill_suidgid) for_create.effective.Remove(CAP_FSETID);
  RETURN_IF_ERROR(syscalls::capset(for_create));
  return create();
}

// Of a file with a name (`flags` with O_CREAT) and of one without (O_TMPFILE,
// `name` then the directory itself).
absl::StatusOr<NewFile> Create(SourceNodes &nodes, const RequestHeader &caller,
                               const SourceNode &parent, std::string_view name,
                               int flags, mode_t mode, mode_t umask,
                               bool kill_suidgid) {
  ASSIGN_OR_RETURN(
      FileDescriptor file, AsCaller(caller, umask, kill_suidgid, [&] {
        return syscalls::openat(parent.fd(), name, flags | O_NOFOLLOW, mode);
      }));
  ASSIGN_OR_RETURN(FileDescriptor object,
                   syscalls::open(ProcFdPath(file), O_PATH | O_CLOEXEC));
  ASSIGN_OR_RETURN(Entry entry, nodes.Enter(std::move(object)));
  return NewFile{.entry = std::move(entry), .file = std::move(file)};
}

timespec TimeToSet(bool set, bool set_now, uint64_t seconds,
                   uint32_t nanoseconds) {
  if (set_now) return {.tv_sec = 0, .tv_nsec = UTIME_NOW};
  if (!set) return {.tv_sec = 0, .tv_nsec = UTIME_OMIT};
  return {.tv_sec = static_cast<time_t>(seconds), .tv_nsec = nanoseconds};
}

}  // namespace

int SourceFlags(uint32_t flags) {
  return (static_cast<int>(flags) & ~(O_DIRECT | O_APPEND)) | O_CLOEXEC;
}

absl::StatusOr<Entry> LookUpName(SourceNodes &nodes, const SourceNode &parent,
                                 std::string_view name) {
  ASSIGN_OR_RETURN(
      FileDescriptor fd,
      syscalls::openat(parent.fd(), name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
  return nodes.Enter(std::move(fd));
}

absl::StatusOr<Entry> LookUpNameInMemory(SourceNodes &nodes,
                                         const SourceNode &parent,
                                         std::string_view name) {
  return bedrock::BlockOnPurpose(
      "RESOLVE_CACHED does not wait, and an open inode is in memory",
      [&]() -> absl::StatusOr<Entry> {
        ASSIGN_OR_RETURN(
            FileDescriptor fd,
            syscalls::openat2(parent.fd(), name, O_PATH | O_NOFOLLOW,
                              RESOLVE_CACHED | RESOLVE_NO_XDEV));
        return nodes.Enter(std::move(fd));
      });
}

absl::StatusOr<Entry> MakeDirectory(SourceNodes &nodes,
                                    const RequestHeader &caller,
                                    const SourceNode &parent,
                                    const dcfs::MkdirRequest &request) {
  RETURN_IF_ERROR(AsCaller(caller, request.umask, /*kill_suidgid=*/false, [&] {
    return syscalls::mkdirat(parent.fd(), request.name, request.mode);
  }));
  return LookUpName(nodes, parent, request.name);
}

absl::StatusOr<Entry> MakeNode(SourceNodes &nodes, const RequestHeader &caller,
                               const SourceNode &parent,
                               const dcfs::MknodRequest &request) {
  RETURN_IF_ERROR(AsCaller(caller, request.umask, /*kill_suidgid=*/false, [&] {
    return syscalls::mknodat(parent.fd(), request.name, request.mode,
                             request.rdev);
  }));
  return LookUpName(nodes, parent, request.name);
}

absl::StatusOr<Entry> MakeSymlink(SourceNodes &nodes,
                                  const RequestHeader &caller,
                                  const SourceNode &parent,
                                  const dcfs::SymlinkRequest &request) {
  RETURN_IF_ERROR(AsCaller(caller, /*umask=*/0, /*kill_suidgid=*/false, [&] {
    return syscalls::symlinkat(request.target, parent.fd(), request.name);
  }));
  return LookUpName(nodes, parent, request.name);
}

absl::StatusOr<NewFile> CreateFile(SourceNodes &nodes,
                                   const RequestHeader &caller,
                                   const SourceNode &parent,
                                   const dcfs::CreateRequest &request) {
  return Create(nodes, caller, parent, request.name,
                SourceFlags(request.flags) | O_CREAT, request.mode,
                request.umask, request.kill_suidgid);
}

absl::StatusOr<NewFile> CreateFile(SourceNodes &nodes,
                                   const RequestHeader &caller,
                                   const SourceNode &parent,
                                   const dcfs::TmpfileRequest &request) {
  return Create(nodes, caller, parent, ".",
                SourceFlags(request.flags) | O_TMPFILE, request.mode,
                request.umask, /*kill_suidgid=*/false);
}

absl::StatusOr<struct stat> ChangeAttributes(
    const SourceNode &node, const dcfs::SetattrRequest &request) {
  // An O_PATH descriptor takes no f*() call; its /proc link leads to the
  // object itself, a symbolic link included.
  std::string path = ProcFdPath(node.fd());
  const dcfs::AttrChanges &changes = request.changes;
  // The kernel leaves it to the server to take setuid and setgid away
  // (kHandleKillprivV2). Before a write or a fallocate it sends a request with
  // no change for that (fs/fuse/dir.c:fuse_setattr, Linux v6.18). It does not
  // say whether the caller may keep them (CAP_FSETID), so root also loses them
  // where the file has capabilities. A change of owner takes them by itself.
  if (changes.kill_suidgid || changes == dcfs::AttrChanges{}) {
    ASSIGN_OR_RETURN(struct stat st, syscalls::fstat(node.fd()));
    mode_t mode = WithoutSetids(st.st_mode);
    if (mode != st.st_mode) {
      RETURN_IF_ERROR(syscalls::chmod(path, mode & ALLPERMS));
    }
  }
  // In the order in which one does not undo another: a change of owner clears
  // setuid bits, and a change of size sets the times.
  if (changes.uid || changes.gid) {
    constexpr uid_t kKeepUser = static_cast<uid_t>(-1);
    constexpr gid_t kKeepGroup = static_cast<gid_t>(-1);
    RETURN_IF_ERROR(syscalls::fchownat(
        node.fd(), "", changes.uid ? request.uid : kKeepUser,
        changes.gid ? request.gid : kKeepGroup, AT_EMPTY_PATH));
  }
  if (changes.mode) RETURN_IF_ERROR(syscalls::chmod(path, request.mode));
  if (changes.size) {
    RETURN_IF_ERROR(
        syscalls::truncate(path, static_cast<int64_t>(request.size)));
  }
  if (changes.atime || changes.mtime || changes.atime_now ||
      changes.mtime_now) {
    std::array<timespec, 2> times = {
        TimeToSet(changes.atime, changes.atime_now, request.atime,
                  request.atimensec),
        TimeToSet(changes.mtime, changes.mtime_now, request.mtime,
                  request.mtimensec)};
    RETURN_IF_ERROR(syscalls::utimensat(DirFd::kCwd, path, times.data(), 0));
  }
  return syscalls::fstat(node.fd());
}

absl::StatusOr<size_t> ReadLink(const SourceNode &node, std::span<char> out) {
  return syscalls::readlinkat(node.fd(), "", out.data(), out.size());
}

absl::StatusOr<struct statvfs> StatFileSystem(const SourceNode &node) {
  return syscalls::fstatvfs(node.fd());
}

absl::Status SyncFileSystem(const SourceNode &node) {
  // syncfs(2) takes no O_PATH descriptor.
  ASSIGN_OR_RETURN(FileDescriptor directory,
                   syscalls::open(ProcFdPath(node.fd()),
                                  O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  return syscalls::syncfs(directory);
}

// An O_PATH descriptor takes no f*xattr(2) either: by its /proc link, as in
// ChangeAttributes.
absl::StatusOr<size_t> GetXattr(const SourceNode &node, std::string_view name,
                                std::span<char> out) {
  return syscalls::getxattr(ProcFdPath(node.fd()), name, out.data(),
                            out.size());
}

absl::StatusOr<size_t> ListXattrs(const SourceNode &node, std::span<char> out) {
  return syscalls::listxattr(ProcFdPath(node.fd()), out.data(), out.size());
}

absl::Status SetXattr(const SourceNode &node,
                      const dcfs::SetxattrRequest &request) {
  std::string_view value(request.value.data(), request.value.size());
  return syscalls::setxattr(ProcFdPath(node.fd()), request.name,
                            bedrock::BlobOf(value),
                            static_cast<int>(request.flags));
}

absl::Status RemoveXattr(const SourceNode &node, std::string_view name) {
  return syscalls::removexattr(ProcFdPath(node.fd()), name);
}

absl::StatusOr<uint64_t> CopyRange(const FileDescriptor &from,
                                   const FileDescriptor &to,
                                   const dcfs::CopyFileRangeRequest &request) {
  // The program that asked is not told of a signal before this is done, and it
  // keeps a thread of the pool. copy_file_range(2) may copy less than asked.
  // chosen: a few hundredths of a second in memory, and enough that the
  // requests cost nothing beside the copy.
  constexpr uint64_t kMostAtOnce = uint64_t{16} << 20;
  return syscalls::copy_file_range(from, request.off_in, to, request.off_out,
                                   std::min(request.length, kMostAtOnce),
                                   static_cast<unsigned int>(request.flags));
}

absl::StatusOr<int64_t> Seek(const FileDescriptor &file,
                             const dcfs::LseekRequest &request) {
  return syscalls::lseek(file, request.offset,
                         static_cast<int>(request.whence));
}

absl::Status Allocate(const FileDescriptor &file,
                      const dcfs::FallocateRequest &request) {
  return syscalls::fallocate(file, static_cast<int>(request.mode),
                             static_cast<int64_t>(request.offset),
                             static_cast<int64_t>(request.length));
}

absl::StatusOr<Listing> ListDirectory(const FileDescriptor &directory,
                                      uint64_t offset, size_t size) {
  // The kernel sends one read of an open directory at a time (fs/fuse/
  // readdir.c:fuse_readdir, Linux v6.18), so no other moves the offset between.
  RETURN_IF_ERROR(
      syscalls::lseek(directory, static_cast<int64_t>(offset), SEEK_SET)
          .status());
  Listing listing{.records = std::vector<char>(size), .entries = {}};
  ASSIGN_OR_RETURN(ssize_t read,
                   syscalls::getdents64(directory, listing.records.data(),
                                        listing.records.size()));
  listing.records.resize(static_cast<size_t>(read));
  RETURN_IF_ERROR(bedrock::ForEveryDirent(listing.records,
                                          [&](const bedrock::Dirent &dirent) {
                                            listing.entries.push_back(dirent);
                                          }));
  return listing;
}

}  // namespace loopback
