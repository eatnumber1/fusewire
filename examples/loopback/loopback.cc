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
#include "ringwork/co.h"
#include "ringwork/registered_buffer.h"
#include "ringwork/status_macros.h"
#include "ringwork/syscalls.h"

namespace loopback {
namespace {

namespace ring = ::co::syscalls;
using ::bedrock::FileDescriptor;
using ::fusewire::AttrReply;
using ::fusewire::Header;
using ::fusewire::StatxReply;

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

// The kernel can't put pages into, or write them from, the few files whose
// driver has none but the old methods, as /proc/self/mem: such a read or write
// gets EFAULT where data is not copied (io_uring/rw.c:loop_rw_iter, Linux
// v7.3). Nothing tells which files those are.
Opened OpenedOf(FileDescriptor fd, uint32_t flags, bool local) {
  auto file = std::make_unique<SourceFile>(std::move(fd), flags, local);
  return {.file = std::move(file), .zero_copy = true};
}

Created CreatedOf(NewFile made, uint32_t flags, bool local) {
  return {.entry = std::move(made.entry),
          .open = OpenedOf(std::move(made.file), flags, local)};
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
co::Co<absl::StatusOr<Opened>> OpenNode(const SourceNode &node, bool local,
                                        uint32_t flags) {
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
  if (!fd.ok()) co_return fd.status();
  co_return OpenedOf(*std::move(fd), flags, local);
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

// Reads at `offset` into all but the first `got` bytes of `out`.
[[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> ReadRest(
    const SourceFile &file, std::span<char> out, size_t got, uint64_t offset) {
  std::span<char> rest = out.subspan(got);
  return ring::pread(file.fd(), rest.data(), rest.size(),
                     static_cast<off_t>(offset));
}
[[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> ReadRest(
    const SourceFile &file, ring::RegisteredBuffer out, size_t got,
    uint64_t offset) {
  return ring::pread(file.fd(), out.After(got), static_cast<off_t>(offset));
}

// Reads what `request` asks for into `out`, which is as large.
template <typename Buffer>
co::Co<absl::StatusOr<size_t>> ReadInto(const SourceFile &file,
                                        const dcfs::ReadRequest &request,
                                        Buffer out) {
  size_t got = 0;
  // A short reply is the end of the file to the kernel, so only that ends it.
  while (got < request.size) {
    absl::StatusOr<size_t> n =
        co_await co::Shielded(ReadRest(file, out, got, request.offset + got));
    if (!n.ok()) co_return n.status();
    if (*n == 0) break;
    got += *n;
  }
  co_return got;
}

[[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> WriteAt(
    const SourceFile &file, std::span<const char> data, uint64_t offset) {
  return ring::pwrite(file.fd(), data.data(), data.size(),
                      static_cast<off_t>(offset));
}
[[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> WriteAt(
    const SourceFile &file, ring::RegisteredBuffer data, uint64_t offset) {
  return ring::pwrite(file.fd(), data, static_cast<off_t>(offset));
}

// Writes `data`, which is that of `request`.
template <typename Buffer>
co::Co<absl::StatusOr<uint32_t>> WriteFrom(const SourceFile &file,
                                           const dcfs::WriteRequest &request,
                                           Buffer data) {
  if (request.kill_suidgid) {
    CO_RETURN_IF_ERROR(co_await ClearSetids(file));
  }
  absl::StatusOr<size_t> written =
      co_await co::Shielded(WriteAt(file, data, request.offset));
  if (!written.ok()) co_return written.status();
  co_return static_cast<uint32_t>(*written);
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
                 .time_gran = 1}};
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

co::Co<absl::StatusOr<StatxReply>> Loopback::Attributes(
    const SourceNode &node) const {
  constexpr unsigned int kMask = STATX_BASIC_STATS | STATX_BTIME;
  // Other file systems than the root's may ask a server.
  absl::StatusOr<struct statx> stx =
      nodes_.OnLocalRoot(node) ? co_await co::Shielded(ring::statx_from_memory(
                                     node.fd(), "", AT_EMPTY_PATH, kMask))
                               : co_await co::Shielded(ring::statx(
                                     node.fd(), "", AT_EMPTY_PATH, kMask));
  if (!stx.ok()) co_return stx.status();
  co_return StatxReply{.attr = StatOf(*stx),
                       .birth_time = BirthOf(*stx),
                       .timeout = absl::ZeroDuration()};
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
  absl::StatusOr<StatxReply> st = co_await Attributes(node);
  if (!st.ok()) co_return st.status();
  NodeRef linked_node = nodes_.Find(node.identity());
  if (linked_node == nullptr) {
    co_return absl::InternalError("the kernel linked a node it does not know");
  }
  co_return EntryOf(std::move(linked_node), st->attr);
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
  absl::StatusOr<StatxReply> st = co_await Attributes(node);
  if (!st.ok()) co_return st.status();
  co_return AttrOf(st->attr);
}

co::Co<absl::StatusOr<StatxReply>> Loopback::Statx(
    const Header & /*header*/, SourceNode &node,
    SourceFile *absl_nullable /*file*/,
    const dcfs::StatxRequest & /*request*/) {
  co_return co_await Attributes(node);
}

co::Co<absl::StatusOr<AttrReply>> Loopback::Setattr(
    const Header & /*header*/, SourceNode &node,
    SourceFile *absl_nullable /*file*/, const dcfs::SetattrRequest &request) {
  absl::StatusOr<struct stat> st =
      co_await OnPool([&] { return ChangeAttributes(node, request); });
  if (!st.ok()) co_return st.status();
  co_return AttrOf(*st);
}

co::Co<absl::StatusOr<std::string>> Loopback::Readlink(
    const Header & /*header*/, SourceNode &node,
    const dcfs::ReadlinkRequest & /*request*/) {
  co_return co_await OnPool([&] { return ReadLink(node); });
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

co::Co<absl::StatusOr<std::string>> Loopback::Getxattr(
    const Header & /*header*/, SourceNode &node,
    const dcfs::GetxattrRequest &request) {
  co_return co_await OnPool([&] { return GetXattr(node, request.name); });
}

co::Co<absl::StatusOr<std::string>> Loopback::Listxattr(
    const Header & /*header*/, SourceNode &node,
    const dcfs::ListxattrRequest & /*request*/) {
  co_return co_await OnPool([&] { return ListXattrs(node); });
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
  co_return co_await OpenNode(node, nodes_.OnLocalRoot(node), request.flags);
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
                                              std::span<char> out) {
  return ReadInto(file, request, out);
}

co::Co<absl::StatusOr<size_t>> Loopback::ReadPages(
    const Header & /*header*/, SourceFile &file,
    const dcfs::ReadRequest &request, ring::RegisteredBuffer pages) {
  return ReadInto(file, request, pages);
}

co::Co<absl::StatusOr<uint32_t>> Loopback::Write(
    const Header & /*header*/, SourceFile &file,
    const dcfs::WriteRequest &request) {
  return WriteFrom(file, request, request.data);
}

co::Co<absl::StatusOr<uint32_t>> Loopback::WritePages(
    const Header & /*header*/, SourceFile &file,
    const dcfs::WriteRequest &request, ring::RegisteredBuffer pages) {
  return WriteFrom(file, request, pages);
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
  co_return co_await OpenNode(node, nodes_.OnLocalRoot(node), request.flags);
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
