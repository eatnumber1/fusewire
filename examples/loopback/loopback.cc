// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/loopback/loopback.h"

#include <fcntl.h>
#include <linux/stat.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>  // IWYU pragma: keep (makedev)
#include <sys/types.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "bedrock/blocking.h"
#include "bedrock/dirents.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "examples/loopback/source_calls.h"
#include "examples/loopback/source_nodes.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "fusewire/transfer.h"
#include "ringwork/co.h"
#include "ringwork/status_macros.h"
#include "ringwork/syscalls.h"

namespace loopback {
namespace {

namespace ring = ::co::syscalls;
using ::bedrock::FileDescriptor;
using ::fusewire::AttrReply;
using ::fusewire::Header;
using ::fusewire::ReadTransfer;
using ::fusewire::StatxReply;
using ::fusewire::WriteTransfer;

template <typename Call>
co::Co<std::invoke_result_t<Call &>> CallOnPool(Call call) {
  std::optional<std::invoke_result_t<Call &>> result;
  absl::StatusOr<int> called = co_await co::Blocking([&] {
    result.emplace(call());
    return 0;
  });
  if (!called.ok()) co_return called.status();
  if (!result.has_value()) co_return absl::InternalError("call was not made");
  co_return *std::move(result);
}

// `co_await OnPool(call)` has a thread of the pool make `call`, which may
// block, and gives what it gives.
template <typename Call>
auto OnPool(Call call) {
  return co::Shielded(CallOnPool(std::move(call)));
}

struct stat StatOf(const struct statx &stx) {
  auto time_of = [](const struct statx_timestamp &time) {
    return timespec{.tv_sec = time.tv_sec, .tv_nsec = time.tv_nsec};
  };
  struct stat st = {};
  st.st_dev = makedev(stx.stx_dev_major, stx.stx_dev_minor);
  st.st_ino = stx.stx_ino;
  st.st_nlink = stx.stx_nlink;
  st.st_mode = stx.stx_mode;
  st.st_uid = stx.stx_uid;
  st.st_gid = stx.stx_gid;
  st.st_rdev = makedev(stx.stx_rdev_major, stx.stx_rdev_minor);
  st.st_size = static_cast<off_t>(stx.stx_size);
  st.st_blksize = static_cast<blksize_t>(stx.stx_blksize);
  st.st_blocks = static_cast<blkcnt_t>(stx.stx_blocks);
  st.st_atim = time_of(stx.stx_atime);
  st.st_mtim = time_of(stx.stx_mtime);
  st.st_ctim = time_of(stx.stx_ctime);
  return st;
}

// When the object was made, if its file system says so.
std::optional<absl::Time> BirthOf(const struct statx &stx) {
  if ((stx.stx_mask & STATX_BTIME) == 0) return std::nullopt;
  return absl::FromUnixSeconds(stx.stx_btime.tv_sec) +
         absl::Nanoseconds(stx.stx_btime.tv_nsec);
}

// As Loopback::Attributes, not for the kernel to keep.
AttrReply AttrOf(const struct stat &st) {
  return {.attr = st, .timeout = absl::ZeroDuration()};
}

// Whether close(2) of `fd` cannot fail. Loopback leaves POSIX locks to the
// kernel, so Flush is not needed to end them (file_system.h, HasSetlk). The
// kernel ignores no_flush when it keeps a writeback cache
// (fs/fuse/file.c:fuse_flush, Linux v6.18); Init does not grant that.
// Lasting() is ext2 or ext4 (source_handles.h). Their file and directory
// operations have no flush (fs/ext2/file.c, fs/ext2/dir.c, fs/ext4/file.c,
// fs/ext4/dir.c, Linux v6.18 and v7.3-rc7), and close returns only that
// error (fs/open.c:filp_flush). A fifo or a device has other operations, so
// Open asks fstat. xfs, btrfs, tmpfs and the rest stay without no_flush.
bool CloseCannotFail(const FileDescriptor &fd, bool local, bool directory) {
  if (!local) return false;
  if (directory) return true;
  absl::StatusOr<struct stat> st = bedrock::BlockOnPurpose(
      "fstat of a local ext2 or ext4 file reads the inode in memory",
      [&] { return bedrock::syscalls::fstat(fd); });
  return st.ok() && S_ISREG(st->st_mode);
}

// With a `backing_id` the kernel reads and writes the file itself.
Opened OpenedOf(FileDescriptor fd, uint32_t flags, bool local,
                std::optional<int32_t> backing_id) {
  auto file = std::make_unique<SourceFile>(std::move(fd), flags, local);
  return {.file = std::move(file), .backing_id = backing_id};
}

// no_flush also skips the kernel's write of mapped pages at close
// (fs/fuse/file.c:fuse_flush, Linux v6.18), so a file open for writing gets it
// only with a backing id, whose pages are the source's. A file open for reading
// alone always gets it: the kernel tells the first close of any open file that
// some page was not written, and no other (mm/filemap.c:filemap_check_errors,
// Linux v6.18 and v7.3). A reader's must not take that from a writer's.
//
// On any other source it still can: a close there may fail for a reader too
// (ACloseGivesTheSourcesError in loopback_test.cc), so the FLUSH has to come,
// and with it the kernel looks for that error first.
void SetNoFlush(Opened &opened, uint32_t flags, bool local, bool directory) {
  if (!local) return;
  bool reads_alone = (flags & O_ACCMODE) == O_RDONLY;
  opened.no_flush =
      CloseCannotFail(opened.file->fd(), local, directory) &&
      (directory || reads_alone || opened.backing_id.has_value());
}

Created CreatedOf(NewFile made, uint32_t flags, bool local) {
  std::optional<int32_t> backing_id = made.entry.node->BackingId();
  Created created = {.entry = std::move(made.entry),
                     .open = OpenedOf(std::move(made.file), flags, local,
                                      backing_id)};
  SetNoFlush(created.open, flags, local, /*directory=*/false);
  return created;
}

// Opens `path`, the /proc link of an object of ext4, whose inode is in memory
// because a descriptor holds it: 1 us where the ring takes 20, because the ring
// gives an open through such a link to another thread. UNAVAILABLE for one that
// has to wait, for the holder of a lease (fcntl(2)). Accepted: one that a
// fanotify(7) watcher of the source has to permit holds up this CPU's requests.
//
// The descriptor keeps O_NONBLOCK, which ext4's reads and writes ignore.
absl::StatusOr<FileDescriptor> OpenFromMemory(const std::string &path,
                                              int flags) {
  return bedrock::BlockOnPurpose(
      "O_NONBLOCK does not wait for a lease, and the inode is in memory",
      [&] { return bedrock::syscalls::open(path, flags | O_NONBLOCK); });
}

// Opens the object behind an O_PATH descriptor. `local`: it is on a file system
// that opens from memory.
co::Co<absl::StatusOr<FileDescriptor>> OpenNode(const SourceNode &node,
                                                bool local, uint32_t flags) {
  // O_NOFOLLOW would refuse the link in /proc.
  int source_flags = SourceFlags(flags) & ~(O_NOFOLLOW | O_CREAT | O_EXCL);
  std::string path = bedrock::ProcFdPath(node.fd());
  absl::StatusOr<FileDescriptor> fd =
      local && (flags & O_TRUNC) == 0
          ? OpenFromMemory(path, source_flags)
          : absl::UnavailableError("not tried from memory");
  if (absl::IsUnavailable(fd.status())) {
    fd = co_await co::Shielded(
        ring::openat(bedrock::DirFd::kCwd, path, source_flags));
  }
  co_return fd;
}

absl::Status ChangeMode(const FileDescriptor &fd, mode_t mode) {
  return bedrock::syscalls::fchmod(fd, mode & ALLPERMS);
}

// Takes setuid and setgid away from `file`, where a write does.
co::Co<absl::Status> ClearSetids(const SourceFile &file) {
  const FileDescriptor &fd = file.fd();
  constexpr unsigned int kMask = STATX_TYPE | STATX_MODE;
  absl::StatusOr<struct statx> stx =
      file.local()
          ? co_await co::Shielded(
                ring::statx_from_memory(fd, "", AT_EMPTY_PATH, kMask))
          : co_await co::Shielded(ring::statx(fd, "", AT_EMPTY_PATH, kMask));
  if (!stx.ok()) co_return stx.status();
  mode_t mode = stx->stx_mode;
  if (WithoutSetids(mode) == mode) co_return absl::OkStatus();
  co_return co_await OnPool(
      [&] { return ChangeMode(fd, WithoutSetids(mode)); });
}

co::Co<absl::Status> Sync(const FileDescriptor &fd, bool data_only) {
  if (data_only) co_return co_await co::Shielded(ring::fdatasync(fd));
  co_return co_await co::Shielded(ring::fsync(fd));
}

}  // namespace

absl::StatusOr<dcfs::InitChoice> Loopback::Init(
    const dcfs::InitOffer &offer) const {
  using enum dcfs::InitFlag;
  dcfs::InitGrants grants(offer);
  // Not READDIRPLUS, which would look up every name of a directory, for
  // attributes that are not kept.
  for (dcfs::InitFlag flag :
       {kAsyncRead, kBigWrites, kAutoInvalData, kAsyncDio, kInitExt, kPosixAcl,
        kDontMask, kHandleKillprivV2, kHasSyncfs}) {
    grants.Grant(flag);
  }
  if (nodes_.Lasting()) grants.Grant(kExportSupport);
  bool passthrough = passthrough_.has_value() && grants.Grant(kPassthrough);
  if (passthrough) nodes_.LetKernelRead(*passthrough_);
  // Without MAX_PAGES a request has 32 pages at most
  // (FUSE_DEFAULT_MAX_PAGES_PER_REQ).
  constexpr uint16_t kDefaultPages = 32;
  // chosen: far more than the requests of a readahead and of closed files that
  // are unanswered at once. The kernel sends each new one, instead of holding
  // it back for one of 12 others to be answered.
  constexpr uint16_t kMaxBackground = 1024;
  bool max_pages = grants.Grant(kMaxPages);
  uint16_t pages = max_pages ? dcfs::kMaxWritePages : kDefaultPages;
  auto page_size = static_cast<uint32_t>(bedrock::syscalls::page_size());
  return dcfs::InitChoice{
      .grants = grants,
      .limits = {.max_readahead = offer.max_readahead,
                 .max_background = kMaxBackground,
                 .max_write = pages * page_size,
                 .max_pages = max_pages ? pages : uint16_t{0},
                 .time_gran = 1,
                 // A source that is stacked on no other file system.
                 .max_stack_depth = passthrough ? 1U : 0U}};
}

co::Co<absl::StatusOr<Entry>> Loopback::Lookup(
    const Header & /*header*/, SourceNode &parent,
    const dcfs::LookupRequest &request) {
  if (nodes_.OnLocalRoot(parent)) {
    absl::StatusOr<Entry> entry =
        LookUpNameInMemory(nodes_, parent, request.name);
    if (entry.ok() || bedrock::StatusToErrno(entry.status()) == ENOENT) {
      co_return entry;
    }
  }
  co_return co_await OnPool(
      [&] { return LookUpName(nodes_, parent, request.name); });
}

[[clang::coro_wrapper]] co::Co<absl::StatusOr<struct statx>>
Loopback::Attributes(const SourceNode &node) const {
  constexpr unsigned int kMask = STATX_BASIC_STATS | STATX_BTIME;
  // Other file systems than the root's may ask a server.
  return nodes_.OnLocalRoot(node)
             ? ring::statx_from_memory(node.fd(), "", AT_EMPTY_PATH, kMask)
             : ring::statx(node.fd(), "", AT_EMPTY_PATH, kMask);
}

co::Co<absl::StatusOr<Entry>> Loopback::LookupId(const Header & /*header*/,
                                                 uint64_t id) {
  co_return co_await OnPool([&] { return nodes_.EnterId(id); });
}

co::Co<absl::StatusOr<Entry>> Loopback::Mknod(
    const Header &header, SourceNode &parent,
    const dcfs::MknodRequest &request) {
  co_return co_await OnPool(
      [&] { return MakeNode(nodes_, header, parent, request); });
}

co::Co<absl::StatusOr<Entry>> Loopback::Mkdir(
    const Header &header, SourceNode &parent,
    const dcfs::MkdirRequest &request) {
  co_return co_await OnPool(
      [&] { return MakeDirectory(nodes_, header, parent, request); });
}

co::Co<absl::StatusOr<Entry>> Loopback::Symlink(
    const Header &header, SourceNode &parent,
    const dcfs::SymlinkRequest &request) {
  co_return co_await OnPool(
      [&] { return MakeSymlink(nodes_, header, parent, request); });
}

co::Co<absl::StatusOr<Entry>> Loopback::Link(const Header & /*header*/,
                                             SourceNode &node,
                                             SourceNode &parent,
                                             const dcfs::LinkRequest &request) {
  absl::Status linked = co_await co::Shielded(
      ring::linkat(node.fd(), "", parent.fd(), request.newname, AT_EMPTY_PATH));
  if (!linked.ok()) co_return linked;
  absl::StatusOr<struct statx> stx = co_await co::Shielded(Attributes(node));
  if (!stx.ok()) co_return stx.status();
  NodeRef linked_node = nodes_.Find(node.identity());
  if (linked_node == nullptr) {
    co_return absl::InternalError("the kernel linked a node it does not know");
  }
  co_return EntryOf(std::move(linked_node), StatOf(*stx));
}

co::Co<absl::Status> Loopback::Unlink(const Header & /*header*/,
                                      SourceNode &parent,
                                      const dcfs::UnlinkRequest &request) {
  co_return co_await co::Shielded(ring::unlinkat(parent.fd(), request.name, 0));
}

co::Co<absl::Status> Loopback::Rmdir(const Header & /*header*/,
                                     SourceNode &parent,
                                     const dcfs::RmdirRequest &request) {
  co_return co_await co::Shielded(
      ring::unlinkat(parent.fd(), request.name, AT_REMOVEDIR));
}

co::Co<absl::Status> Loopback::Rename(const Header & /*header*/,
                                      SourceNode &old_parent,
                                      SourceNode &new_parent,
                                      const dcfs::RenameRequest &request) {
  co_return co_await co::Shielded(
      ring::renameat2(old_parent.fd(), request.oldname, new_parent.fd(),
                      request.newname, request.flags));
}

co::Co<absl::StatusOr<AttrReply>> Loopback::Getattr(
    const Header & /*header*/, SourceNode &node,
    SourceFile *absl_nullable /*file*/,
    const dcfs::GetattrRequest & /*request*/) {
  absl::StatusOr<struct statx> stx = co_await co::Shielded(Attributes(node));
  if (!stx.ok()) co_return stx.status();
  co_return AttrOf(StatOf(*stx));
}

co::Co<absl::StatusOr<StatxReply>> Loopback::Statx(
    const Header & /*header*/, SourceNode &node,
    SourceFile *absl_nullable /*file*/,
    const dcfs::StatxRequest & /*request*/) {
  absl::StatusOr<struct statx> stx = co_await co::Shielded(Attributes(node));
  if (!stx.ok()) co_return stx.status();
  // No timeout: the source can change without the kernel hearing of it.
  co_return StatxReply{.attr = StatOf(*stx),
                       .birth_time = BirthOf(*stx),
                       .timeout = absl::ZeroDuration()};
}

co::Co<absl::StatusOr<AttrReply>> Loopback::Setattr(
    const Header & /*header*/, SourceNode &node,
    SourceFile *absl_nullable /*file*/, const dcfs::SetattrRequest &request) {
  absl::StatusOr<struct stat> st =
      co_await OnPool([&] { return ChangeAttributes(node, request); });
  if (!st.ok()) co_return st.status();
  co_return AttrOf(*st);
}

co::Co<absl::StatusOr<size_t>> Loopback::Readlink(
    const Header & /*header*/, SourceNode &node,
    const dcfs::ReadlinkRequest & /*request*/, std::span<char> out) {
  co_return co_await OnPool([&] { return ReadLink(node, out); });
}

co::Co<absl::StatusOr<struct statvfs>> Loopback::Statfs(
    const Header & /*header*/, SourceNode &node,
    const dcfs::StatfsRequest & /*request*/) {
  co_return co_await OnPool([&] { return StatFileSystem(node); });
}

co::Co<absl::Status> Loopback::Syncfs(const Header & /*header*/,
                                      SourceNode &node,
                                      const dcfs::SyncfsRequest & /*request*/) {
  co_return co_await OnPool([&] { return SyncFileSystem(node); });
}

co::Co<absl::StatusOr<size_t>> Loopback::Getxattr(
    const Header & /*header*/, SourceNode &node,
    const dcfs::GetxattrRequest &request, std::span<char> out) {
  co_return co_await OnPool([&] { return GetXattr(node, request.name, out); });
}

co::Co<absl::StatusOr<size_t>> Loopback::Listxattr(
    const Header & /*header*/, SourceNode &node,
    const dcfs::ListxattrRequest & /*request*/, std::span<char> out) {
  co_return co_await OnPool([&] { return ListXattrs(node, out); });
}

co::Co<absl::Status> Loopback::Setxattr(const Header & /*header*/,
                                        SourceNode &node,
                                        const dcfs::SetxattrRequest &request) {
  co_return co_await OnPool([&] { return SetXattr(node, request); });
}

co::Co<absl::Status> Loopback::Removexattr(
    const Header & /*header*/, SourceNode &node,
    const dcfs::RemovexattrRequest &request) {
  co_return co_await OnPool([&] { return RemoveXattr(node, request.name); });
}

co::Co<absl::StatusOr<Opened>> Loopback::Open(
    const Header & /*header*/, SourceNode &node,
    const dcfs::OpenRequest &request) {
  bool local = nodes_.OnLocalRoot(node);
  absl::StatusOr<FileDescriptor> fd =
      co_await OpenNode(node, local, request.flags);
  if (!fd.ok()) co_return fd.status();
  Opened opened =
      OpenedOf(*std::move(fd), request.flags, local, node.BackingId());
  SetNoFlush(opened, request.flags, local, /*directory=*/false);
  co_return opened;
}

co::Co<absl::StatusOr<Created>> Loopback::Create(
    const Header &header, SourceNode &parent,
    const dcfs::CreateRequest &request) {
  absl::StatusOr<NewFile> made = co_await OnPool(
      [&] { return CreateFile(nodes_, header, parent, request); });
  if (!made.ok()) co_return made.status();
  co_return CreatedOf(*std::move(made), request.flags,
                      nodes_.OnLocalRoot(parent));
}

co::Co<absl::StatusOr<Created>> Loopback::Tmpfile(
    const Header &header, SourceNode &parent,
    const dcfs::TmpfileRequest &request) {
  absl::StatusOr<NewFile> made = co_await OnPool(
      [&] { return CreateFile(nodes_, header, parent, request); });
  if (!made.ok()) co_return made.status();
  co_return CreatedOf(*std::move(made), request.flags,
                      nodes_.OnLocalRoot(parent));
}

co::Co<absl::StatusOr<size_t>> Loopback::Read(const Header & /*header*/,
                                              SourceFile &file,
                                              const dcfs::ReadRequest &request,
                                              ReadTransfer out) {
  size_t got = 0;
  // A short reply is the end of the file to the kernel, so only that ends it.
  while (got < request.size) {
    auto offset = static_cast<off_t>(request.offset + got);
    absl::StatusOr<size_t> n =
        co_await co::Shielded(out.After(got).ReadFrom(file.fd(), offset));
    if (!n.ok()) co_return n.status();
    if (*n == 0) break;
    got += *n;
  }
  co_return got;
}

co::Co<absl::StatusOr<uint32_t>> Loopback::Write(
    const Header & /*header*/, SourceFile &file,
    const dcfs::WriteRequest &request, WriteTransfer data) {
  if (request.kill_suidgid) {
    CO_RETURN_IF_ERROR(co_await ClearSetids(file));
  }
  absl::StatusOr<size_t> written = co_await co::Shielded(
      data.WriteTo(file.fd(), static_cast<off_t>(request.offset)));
  if (!written.ok()) co_return written.status();
  co_return static_cast<uint32_t>(*written);
}

co::Co<absl::StatusOr<uint64_t>> Loopback::CopyFileRange(
    const Header & /*header*/, SourceFile &from, SourceFile &to,
    const dcfs::CopyFileRangeRequest &request) {
  co_return co_await OnPool(
      [&] { return CopyRange(from.fd(), to.fd(), request); });
}

co::Co<absl::StatusOr<int64_t>> Loopback::Lseek(
    const Header & /*header*/, SourceFile &file,
    const dcfs::LseekRequest &request) {
  co_return co_await OnPool([&] { return Seek(file.fd(), request); });
}

co::Co<absl::Status> Loopback::Fallocate(
    const Header & /*header*/, SourceFile &file,
    const dcfs::FallocateRequest &request) {
  co_return co_await OnPool([&] { return Allocate(file.fd(), request); });
}

co::Co<absl::Status> Loopback::Fsync(const Header & /*header*/,
                                     SourceFile &file,
                                     const dcfs::FsyncRequest &request) {
  co_return co_await Sync(file.fd(), request.datasync);
}

co::Co<absl::Status> Loopback::Flush(const Header & /*header*/,
                                     SourceFile &file,
                                     const dcfs::FlushRequest & /*request*/) {
  co_return co_await OnPool([&]() -> absl::Status {
    absl::StatusOr<FileDescriptor> copy = bedrock::syscalls::dup(file.fd());
    if (!copy.ok()) return copy.status();
    return copy->Close();
  });
}

co::Co<absl::Status> Loopback::Release(
    const Header & /*header*/, absl_nonnull std::unique_ptr<SourceFile> file,
    const dcfs::ReleaseRequest & /*request*/) {
  CloseFile(std::move(file));
  co_return absl::OkStatus();
}

void Loopback::CloseFile(absl_nonnull std::unique_ptr<SourceFile> file) {
  if (!file->local() || !file->only_reads()) {
    closer_.Close(file->TakeFd());
    return;
  }
  // The kernel forgets the node, whose descriptor holds the inode, after it
  // closes the last file of it. What a reader's close may still do is to start
  // the write of a file that was truncated and written again, once (fs/ext4/
  // file.c:ext4_release_file, Linux v6.18).
  bedrock::BlockOnPurpose("the last close of a reader frees nothing on ext4",
                          [&] { file.reset(); });
}

co::Co<absl::StatusOr<Opened>> Loopback::Opendir(
    const Header & /*header*/, SourceNode &node,
    const dcfs::OpendirRequest &request) {
  bool local = nodes_.OnLocalRoot(node);
  absl::StatusOr<FileDescriptor> fd =
      co_await OpenNode(node, local, request.flags);
  if (!fd.ok()) co_return fd.status();
  Opened opened =
      OpenedOf(*std::move(fd), request.flags, local, std::nullopt);
  SetNoFlush(opened, request.flags, local, /*directory=*/true);
  co_return opened;
}

co::Generator<fusewire::DirEntry> Loopback::Readdir(
    const Header & /*header*/, SourceFile &file,
    const dcfs::ReaddirRequest &request) {
  // An entry takes at least as many bytes in the reply as in the listing, so
  // the reply never has room for more than one listing of its size.
  absl::StatusOr<Listing> listing = co_await OnPool(
      [&] { return ListDirectory(file.fd(), request.offset, request.size); });
  if (!listing.ok()) co_return listing.status();
  for (const bedrock::Dirent &entry : listing->entries) {
    co_yield fusewire::DirEntry{
        .name = entry.name,
        .ino = entry.ino,
        .mode = bedrock::ModeOfDirentType(entry.type),
        .next_offset = static_cast<uint64_t>(entry.next)};
  }
  co_return absl::OkStatus();
}

co::Co<absl::Status> Loopback::Fsyncdir(const Header & /*header*/,
                                        SourceFile &file,
                                        const dcfs::FsyncdirRequest &request) {
  co_return co_await Sync(file.fd(), request.datasync);
}

co::Co<absl::Status> Loopback::Releasedir(
    const Header & /*header*/, absl_nonnull std::unique_ptr<SourceFile> file,
    const dcfs::ReleasedirRequest & /*request*/) {
  CloseFile(std::move(file));
  co_return absl::OkStatus();
}

}  // namespace loopback
