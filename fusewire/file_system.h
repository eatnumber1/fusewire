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
#include <span>
#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"

namespace fusewire {

// The attributes of a file, which the kernel keeps for `timeout`.
struct AttrReply {
  struct stat attr = {};
  absl::Duration timeout;
};

// A file that is new, and open.
struct CreateReply {
  dcfs::EntryReply entry;
  dcfs::OpenReply open;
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
struct DirEntryPlus {
  std::string_view name;
  dcfs::EntryReply entry;
  uint64_t next_offset = 0;
};

// What a connection serves. Each method answers one request of the kernel; the
// header has the node it is about and the caller. An error is the program's
// errno (bedrock::StatusToErrno).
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

  // Names.
  virtual co::Co<absl::StatusOr<dcfs::EntryReply>> Lookup(
      const Header &header, const dcfs::LookupRequest &request) = 0;
  virtual co::Co<absl::StatusOr<dcfs::EntryReply>> Mknod(
      const Header &header, const dcfs::MknodRequest &request) = 0;
  virtual co::Co<absl::StatusOr<dcfs::EntryReply>> Mkdir(
      const Header &header, const dcfs::MkdirRequest &request) = 0;
  virtual co::Co<absl::StatusOr<dcfs::EntryReply>> Symlink(
      const Header &header, const dcfs::SymlinkRequest &request) = 0;
  virtual co::Co<absl::StatusOr<dcfs::EntryReply>> Link(
      const Header &header, const dcfs::LinkRequest &request) = 0;
  virtual co::Co<absl::Status> Unlink(const Header &header,
                                      const dcfs::UnlinkRequest &request) = 0;
  virtual co::Co<absl::Status> Rmdir(const Header &header,
                                     const dcfs::RmdirRequest &request) = 0;
  virtual co::Co<absl::Status> Rename(const Header &header,
                                      const dcfs::RenameRequest &request) = 0;

  // The kernel has dropped lookups that it counted: one for each entry that a
  // method above, Create, Tmpfile or Readdirplus gave it. As
  // RequestServer::Forget, which says when it may come. It has no reply.
  virtual void Forget(std::span<const dcfs::ForgetOne> forgets) = 0;
  // As RequestServer::ForgetsFirst.
  virtual bool ForgetsFirst() const = 0;

  // Nodes.
  virtual co::Co<absl::StatusOr<AttrReply>> Getattr(
      const Header &header, const dcfs::GetattrRequest &request) = 0;
  virtual co::Co<absl::StatusOr<AttrReply>> Setattr(
      const Header &header, const dcfs::SetattrRequest &request) = 0;
  virtual co::Co<absl::StatusOr<std::string>> Readlink(
      const Header &header, const dcfs::ReadlinkRequest &request) = 0;
  virtual co::Co<absl::Status> Access(const Header &header,
                                      const dcfs::AccessRequest &request) = 0;
  virtual co::Co<absl::StatusOr<struct statvfs>> Statfs(
      const Header &header, const dcfs::StatfsRequest &request) = 0;

  // Extended attributes. The first two give the whole value or list, whatever
  // size the program asked for: it gets that, or ERANGE, or only the size.
  virtual co::Co<absl::StatusOr<std::string>> Getxattr(
      const Header &header, const dcfs::GetxattrRequest &request) = 0;
  virtual co::Co<absl::StatusOr<std::string>> Listxattr(
      const Header &header, const dcfs::ListxattrRequest &request) = 0;
  virtual co::Co<absl::Status> Setxattr(
      const Header &header, const dcfs::SetxattrRequest &request) = 0;
  virtual co::Co<absl::Status> Removexattr(
      const Header &header, const dcfs::RemovexattrRequest &request) = 0;

  // Open files.
  virtual co::Co<absl::StatusOr<dcfs::OpenReply>> Open(
      const Header &header, const dcfs::OpenRequest &request) = 0;
  virtual co::Co<absl::StatusOr<CreateReply>> Create(
      const Header &header, const dcfs::CreateRequest &request) = 0;
  virtual co::Co<absl::StatusOr<CreateReply>> Tmpfile(
      const Header &header, const dcfs::TmpfileRequest &request) = 0;
  // Reads into `out`, which the kernel takes the data from, and gives how many
  // bytes: fewer than `out` has only at the file's end.
  virtual co::Co<absl::StatusOr<size_t>> Read(const Header &header,
                                              const dcfs::ReadRequest &request,
                                              std::span<char> out) = 0;
  virtual co::Co<absl::StatusOr<uint32_t>> Write(
      const Header &header, const dcfs::WriteRequest &request) = 0;
  virtual co::Co<absl::StatusOr<uint64_t>> CopyFileRange(
      const Header &header, const dcfs::CopyFileRangeRequest &request) = 0;
  virtual co::Co<absl::StatusOr<int64_t>> Lseek(
      const Header &header, const dcfs::LseekRequest &request) = 0;
  virtual co::Co<absl::StatusOr<IoctlReply>> Ioctl(
      const Header &header, const dcfs::FuseIoctlRequest &request) = 0;
  virtual co::Co<absl::Status> Fallocate(
      const Header &header, const dcfs::FallocateRequest &request) = 0;
  virtual co::Co<absl::Status> Fsync(const Header &header,
                                     const dcfs::FsyncRequest &request) = 0;
  virtual co::Co<absl::Status> Flush(const Header &header,
                                     const dcfs::FlushRequest &request) = 0;
  virtual co::Co<absl::Status> Release(const Header &header,
                                       const dcfs::ReleaseRequest &request) = 0;

  // Open directories. A read gives the entries from the request's offset on,
  // and is dropped when the next one does not fit. So it goes on after a
  // `co_yield` only if the program gets that entry: this is where Readdirplus
  // counts a lookup. An error after the first entry is not seen; the program's
  // next read starts there.
  virtual co::Co<absl::StatusOr<dcfs::OpenReply>> Opendir(
      const Header &header, const dcfs::OpendirRequest &request) = 0;
  virtual co::Generator<DirEntry> Readdir(
      const Header &header, const dcfs::ReaddirRequest &request) = 0;
  virtual co::Generator<DirEntryPlus> Readdirplus(
      const Header &header, const dcfs::ReaddirplusRequest &request) = 0;
  virtual co::Co<absl::Status> Fsyncdir(
      const Header &header, const dcfs::FsyncdirRequest &request) = 0;
  virtual co::Co<absl::Status> Releasedir(
      const Header &header, const dcfs::ReleasedirRequest &request) = 0;
};

// Has `file_system`, which outlives this, answer the requests of a connection.
class FileSystemServer final : public RequestServer {
 public:
  explicit FileSystemServer(FileSystem &file_system)
      : file_system_(file_system) {}
  ~FileSystemServer() override = default;
  FileSystemServer(const FileSystemServer &) = delete;
  FileSystemServer &operator=(const FileSystemServer &) = delete;
  FileSystemServer(FileSystemServer &&) = delete;
  FileSystemServer &operator=(FileSystemServer &&) = delete;

  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &slot) override;
  void Forget(std::span<const dcfs::ForgetOne> forgets) override {
    file_system_.Forget(forgets);
  }
  bool ForgetsFirst() const override { return file_system_.ForgetsFirst(); }

 private:
  FileSystem &file_system_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_FILE_SYSTEM_H_
