// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A file system as a class of coroutines, one for each request, whose results
// are the replies.
#ifndef FUSEWIRE_FILE_SYSTEM_H_
#define FUSEWIRE_FILE_SYSTEM_H_

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/kernel_holds.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"

namespace fusewire {

// The attributes of a file, which the kernel keeps for `timeout`.
struct AttrReply {
  struct stat attr = {};
  absl::Duration timeout;
};

// The same, and when the file was made, if that is known.
struct StatxReply {
  struct stat attr = {};
  std::optional<absl::Time> birth_time;
  absl::Duration timeout;
};

// What a name leads to. The kernel holds the node from the reply on until its
// last FORGET, and so does the server.
struct Entry {
  // The number that the kernel calls the node by, which the file system
  // chooses. Never 0, but for a name that does not exist: the kernel keeps that
  // for `entry_timeout`, and `node` is null.
  uint64_t id = 0;
  absl_nullable std::shared_ptr<Node> node = nullptr;
  uint64_t generation = 0;
  struct stat attr = {};
  absl::Duration entry_timeout;
  absl::Duration attr_timeout;
};

// A file or directory that is open. The server has it until its Release.
struct Opened {
  absl_nullable std::unique_ptr<OpenFile> file = nullptr;
  // As dcfs::OpenReply's.
  std::optional<int32_t> backing_id = std::nullopt;
  bool no_flush = false;
};

// A file that is new, and open.
struct Created {
  Entry entry;
  Opened open;
};

// An ioctl's result, 0 or a negative errno, and what the kernel copies to the
// program in either case, at most FuseIoctlRequest::out_size bytes.
struct IoctlReply {
  int32_t result = 0;
  std::string out;
};

// An entry of a directory. A read that starts at `next_offset` gives the entry
// after it.
struct DirEntry {
  std::string_view name;
  uint64_t ino = 0;
  // Its type bits count.
  mode_t mode = 0;
  uint64_t next_offset = 0;
};
// With an `entry.id` of 0 the kernel gets the name, and holds no node. It holds
// none for "." and ".." either, whose `entry.node` may be null.
struct DirEntryPlus {
  std::string_view name;
  Entry entry;
  uint64_t next_offset = 0;
};

// What a connection serves. Each method answers one request of the kernel; the
// header has the caller. An error is the program's errno
// (bedrock::StatusToErrno).
//
// A method gets the node or the open file that the request is about, each of
// the type that the file system gave. A node stays until the coroutine has
// ended, though the kernel forget it, and an open file until its Release, which
// the kernel asks for once no other request uses it. A request that names one
// which the server does not have is answered with ESTALE or EBADF, and comes to
// no method. The numbers in the request are the kernel's names for the same.
//
// The methods run on all the threads of a RingServer at once, each on the
// thread that its request came to, which it must not block. The header and the
// request outlive the coroutine, and what they point to stays as it is until
// the coroutine has ended.
//
// An error of ENOSYS becomes EOPNOTSUPP: at the former the kernel never asks
// for the operation again (dcfs::ReplyError).
class FileSystem {
 public:
  FileSystem() = default;
  FileSystem(const FileSystem &) = delete;
  FileSystem &operator=(const FileSystem &) = delete;
  FileSystem(FileSystem &&) = delete;
  FileSystem &operator=(FileSystem &&) = delete;
  virtual ~FileSystem();

  using Header = dcfs::RequestHeader;

  // Names in the directory `parent`. An NFS server asks for "..", and never for
  // ".", which is LookupId's.
  virtual co::Co<absl::StatusOr<Entry>> Lookup(
      const Header &header, Node &parent,
      const dcfs::LookupRequest &request) = 0;
  // Finds the node numbered `id`, which the kernel holds no more: an NFS client
  // still has a handle of it (fs/fuse/inode.c:fuse_get_dentry, Linux v6.18).
  // Only a file system that is granted kExportSupport is asked. ENOENT and
  // ESTALE both give the client ESTALE.
  virtual co::Co<absl::StatusOr<Entry>> LookupId(const Header &header,
                                                 uint64_t id) = 0;
  virtual co::Co<absl::StatusOr<Entry>> Mknod(
      const Header &header, Node &parent,
      const dcfs::MknodRequest &request) = 0;
  virtual co::Co<absl::StatusOr<Entry>> Mkdir(
      const Header &header, Node &parent,
      const dcfs::MkdirRequest &request) = 0;
  virtual co::Co<absl::StatusOr<Entry>> Symlink(
      const Header &header, Node &parent,
      const dcfs::SymlinkRequest &request) = 0;
  // Gives `node` another name.
  virtual co::Co<absl::StatusOr<Entry>> Link(
      const Header &header, Node &node, Node &parent,
      const dcfs::LinkRequest &request) = 0;
  virtual co::Co<absl::Status> Unlink(const Header &header, Node &parent,
                                      const dcfs::UnlinkRequest &request) = 0;
  virtual co::Co<absl::Status> Rmdir(const Header &header, Node &parent,
                                     const dcfs::RmdirRequest &request) = 0;
  virtual co::Co<absl::Status> Rename(const Header &header, Node &old_parent,
                                      Node &new_parent,
                                      const dcfs::RenameRequest &request) = 0;

  // As RequestServer::ForgetsFirst.
  virtual bool ForgetsFirst() const = 0;

  // Nodes. `file` is the open file that the program named the node by, if it
  // did.
  virtual co::Co<absl::StatusOr<AttrReply>> Getattr(
      const Header &header, Node &node, OpenFile *absl_nullable file,
      const dcfs::GetattrRequest &request) = 0;
  // In the place of Getattr when the program asks for the birth time.
  virtual co::Co<absl::StatusOr<StatxReply>> Statx(
      const Header &header, Node &node, OpenFile *absl_nullable file,
      const dcfs::StatxRequest &request) = 0;
  virtual co::Co<absl::StatusOr<AttrReply>> Setattr(
      const Header &header, Node &node, OpenFile *absl_nullable file,
      const dcfs::SetattrRequest &request) = 0;
  virtual co::Co<absl::StatusOr<std::string>> Readlink(
      const Header &header, Node &node,
      const dcfs::ReadlinkRequest &request) = 0;
  virtual co::Co<absl::Status> Access(const Header &header, Node &node,
                                      const dcfs::AccessRequest &request) = 0;
  virtual co::Co<absl::StatusOr<struct statvfs>> Statfs(
      const Header &header, Node &node, const dcfs::StatfsRequest &request) = 0;
  // Makes durable all that was written to the mount, whose root `node` is: a
  // syncfs(2) of it or a sync(2). The kernel calls it only if it granted
  // dcfs::InitFlag::kHasSyncfs, and after the WRITEs of its dirty pages were
  // answered (fs/fuse/inode.c:fuse_sync_fs_writes, Linux v7.3.9). It holds the
  // mount's s_umount until the reply (fs/sync.c), so this must not wait for the
  // end of the mount.
  virtual co::Co<absl::Status> Syncfs(const Header &header, Node &node,
                                      const dcfs::SyncfsRequest &request) = 0;

  // Extended attributes. The first two give the whole value or list, whatever
  // size the program asked for: it gets that, or ERANGE, or only the size.
  virtual co::Co<absl::StatusOr<std::string>> Getxattr(
      const Header &header, Node &node,
      const dcfs::GetxattrRequest &request) = 0;
  virtual co::Co<absl::StatusOr<std::string>> Listxattr(
      const Header &header, Node &node,
      const dcfs::ListxattrRequest &request) = 0;
  virtual co::Co<absl::Status> Setxattr(
      const Header &header, Node &node,
      const dcfs::SetxattrRequest &request) = 0;
  virtual co::Co<absl::Status> Removexattr(
      const Header &header, Node &node,
      const dcfs::RemovexattrRequest &request) = 0;

  // Open files. Release gets the file back, because the end of its use may have
  // to wait, which a destructor must not do here.
  virtual co::Co<absl::StatusOr<Opened>> Open(
      const Header &header, Node &node, const dcfs::OpenRequest &request) = 0;
  virtual co::Co<absl::StatusOr<Created>> Create(
      const Header &header, Node &parent,
      const dcfs::CreateRequest &request) = 0;
  virtual co::Co<absl::StatusOr<Created>> Tmpfile(
      const Header &header, Node &parent,
      const dcfs::TmpfileRequest &request) = 0;
  // Reads into `out`, which the kernel takes the data from, and gives how many
  // bytes: fewer than `out` has only at the file's end.
  virtual co::Co<absl::StatusOr<size_t>> Read(const Header &header,
                                              OpenFile &file,
                                              const dcfs::ReadRequest &request,
                                              std::span<char> out) = 0;
  virtual co::Co<absl::StatusOr<uint32_t>> Write(
      const Header &header, OpenFile &file,
      const dcfs::WriteRequest &request) = 0;
  virtual co::Co<absl::StatusOr<uint64_t>> CopyFileRange(
      const Header &header, OpenFile &from, OpenFile &to,
      const dcfs::CopyFileRangeRequest &request) = 0;
  virtual co::Co<absl::StatusOr<int64_t>> Lseek(
      const Header &header, OpenFile &file,
      const dcfs::LseekRequest &request) = 0;
  virtual co::Co<absl::StatusOr<IoctlReply>> Ioctl(
      const Header &header, OpenFile &file,
      const dcfs::FuseIoctlRequest &request) = 0;
  virtual co::Co<absl::Status> Fallocate(
      const Header &header, OpenFile &file,
      const dcfs::FallocateRequest &request) = 0;
  virtual co::Co<absl::Status> Fsync(const Header &header, OpenFile &file,
                                     const dcfs::FsyncRequest &request) = 0;
  virtual co::Co<absl::Status> Flush(const Header &header, OpenFile &file,
                                     const dcfs::FlushRequest &request) = 0;
  virtual co::Co<absl::Status> Release(
      const Header &header, absl_nonnull std::unique_ptr<OpenFile> file,
      const dcfs::ReleaseRequest &request) = 0;

  // Locks, which come here only with dcfs::InitFlag::kPosixLocks or
  // kFlockLocks. Getlk gives the lock that dcfs::GetlkRequest asks for, or
  // none. A Setlk may wait for as long as another has the lock, but for the
  // exception at kSlotsOfQueue (ring_server.h). A signal cancels it as
  // RequestServer::Serve says, and it must not hold the lock then.
  //
  // The kernel ends no lock when a program closes the file or dies. Flush ends
  // the fcntl(2) locks of its `lock_owner`: such a file has no
  // Opened::no_flush. Release ends all that were taken through its open file,
  // of any owner (fs/locks.c:locks_remove_file finds none, Linux v7.3.9).
  virtual co::Co<absl::StatusOr<std::optional<dcfs::FileLock>>> Getlk(
      const Header &header, OpenFile &file,
      const dcfs::GetlkRequest &request) = 0;
  virtual co::Co<absl::Status> Setlk(const Header &header, OpenFile &file,
                                     const dcfs::SetlkRequest &request) = 0;

  // Whether Poll is served. If not, the kernel asks once and never again, and
  // every file is ready at all times, as one on a disk is.
  virtual bool Polls() const = 0;
  // Which of poll(2)'s events are there now, of those that the request asks
  // for, and POLLERR and POLLHUP. One that is always ready has POLLIN, POLLOUT,
  // POLLRDNORM and POLLWRNORM. An error is a POLLERR. This does not wait.
  //
  // If `waits`, the file system calls WakePollers (notices.h) with the
  // request's `kernel_handle` at the next event, whatever this gave: with
  // EPOLLET a program waits though some are there. It has the handle before it
  // looks for events, or it misses one that comes in between. The kernel then
  // asks again, so a wakeup too many does no harm.
  virtual co::Co<absl::StatusOr<uint32_t>> Poll(
      const Header &header, OpenFile &file,
      const dcfs::PollRequest &request) = 0;

  // Open directories. A read gives the entries from the request's offset on,
  // and is dropped when the next one does not fit. So it goes on after a
  // `co_yield` only if the program gets that entry. An error after the first
  // entry is not seen; the program's next read starts there.
  virtual co::Co<absl::StatusOr<Opened>> Opendir(
      const Header &header, Node &node,
      const dcfs::OpendirRequest &request) = 0;
  virtual co::Generator<DirEntry> Readdir(
      const Header &header, OpenFile &file,
      const dcfs::ReaddirRequest &request) = 0;
  virtual co::Generator<DirEntryPlus> Readdirplus(
      const Header &header, OpenFile &file,
      const dcfs::ReaddirplusRequest &request) = 0;
  virtual co::Co<absl::Status> Fsyncdir(
      const Header &header, OpenFile &file,
      const dcfs::FsyncdirRequest &request) = 0;
  virtual co::Co<absl::Status> Releasedir(
      const Header &header, absl_nonnull std::unique_ptr<OpenFile> file,
      const dcfs::ReleasedirRequest &request) = 0;
};

// Has `file_system`, which outlives this, answer the requests of a connection,
// and keeps for it the nodes and open files that the kernel holds. It destroys
// those that are left with itself: once the connection has ended the kernel
// forgets and releases no more.
class FileSystemServer final : public RequestServer {
 public:
  // `root` is the node of the mount's own directory.
  FileSystemServer(FileSystem &file_system,
                   absl_nonnull std::shared_ptr<Node> root)
      : file_system_(file_system), holds_(std::move(root)) {}
  ~FileSystemServer() override = default;
  FileSystemServer(const FileSystemServer &) = delete;
  FileSystemServer &operator=(const FileSystemServer &) = delete;
  FileSystemServer(FileSystemServer &&) = delete;
  FileSystemServer &operator=(FileSystemServer &&) = delete;

  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &slot) override;
  // The same for a request that is decoded already, with its answer in `reply`.
  // Both outlive the coroutine.
  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> Answer(
      const dcfs::DecodedRequest &request, std::span<char> reply);
  void Forget(std::span<const dcfs::ForgetOne> forgets) override {
    holds_.Forget(forgets);
  }
  bool ForgetsFirst() const override { return file_system_.ForgetsFirst(); }

 private:
  FileSystem &file_system_;
  KernelHolds holds_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_FILE_SYSTEM_H_
