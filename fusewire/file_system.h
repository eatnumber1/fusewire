// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What a file system is: a class with a coroutine for each request that it
// serves, whose results are the replies. FileSystemServer calls them.
#ifndef FUSEWIRE_FILE_SYSTEM_H_
#define FUSEWIRE_FILE_SYSTEM_H_

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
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
#include "fusewire/node_ref.h"
#include "fusewire/transfer.h"
#include "ringwork/co.h"

namespace fusewire {

// Who asks, and for which node.
using Header = dcfs::RequestHeader;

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
template <typename Node>
struct Entry {
  // The number that the kernel calls the node by, which the file system
  // chooses. Not OwnFile::kNode (own_file.h), the largest of all, which the
  // server has: the program gets EIO for an entry with it. Never 0, but for a
  // name that does not exist: the kernel keeps that for `entry_timeout`, and
  // `node` is null.
  uint64_t id = 0;
  absl_nullable NodeRef<Node> node = nullptr;
  uint64_t generation = 0;
  struct stat attr = {};
  absl::Duration entry_timeout;
  absl::Duration attr_timeout;
};

// A file or directory that is open. The server has it until its Release.
template <typename OpenFile>
struct Opened {
  absl_nullable std::unique_ptr<OpenFile> file = nullptr;
  // As dcfs::OpenReply's.
  std::optional<int32_t> backing_id = std::nullopt;
  bool no_flush = false;
  bool direct_io = false;
  bool parallel_direct_writes = false;
  bool keep_listing = false;
  // Only for a file system with both forms of Read and Write: whether this file
  // gets those with a transfer.
  bool by_transfer = false;
};

// A file that is new, and open.
template <typename Node, typename OpenFile>
struct Created {
  Entry<Node> entry;
  Opened<OpenFile> open;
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
template <typename Node>
struct DirEntryPlus {
  std::string_view name;
  Entry<Node> entry;
  uint64_t next_offset = 0;
};

// The methods.
//
// Each concept below is one method that a file system may have, the way that it
// is called and what it returns. FileSystem, at the end, says which it must
// have. One that it does not have is answered as the comment says, mostly as
// the kernel answers for a file system of its own that lacks the operation.
//
// The methods run on all the threads of a RingServer at once, each on the
// thread that its request came to, which it must not block. An error is the
// program's errno (bedrock::StatusToErrno), and an ENOSYS becomes EOPNOTSUPP:
// at the former the kernel never asks for the operation again
// (dcfs::ReplyError).
//
// The header, the request and what they point to stay as they are until the
// coroutine has ended. So does a node, though the kernel forget it. An open
// file stays until its Release, which the kernel asks for once no other request
// uses it. A request that names one which the server does not have is answered
// with ESTALE or EBADF, and comes to no method. The numbers in the request are
// the kernel's names for the same.

// What a method of the file system `F` may be called with.
template <typename F, typename Request>
struct Call {
  F &files;
  const Header &header;
  const Request &request;
  // What the request is about.
  F::Node &node;
  F::OpenFile &file;
  // The node where a request has two, as that of a name's new directory.
  F::Node &other_node;
  F::OpenFile &other_file;
  // The open file that the program named the node by, if it did.
  F::OpenFile *absl_nullable maybe_file;
};
// What the methods return.
using Done = co::Co<absl::Status>;
template <typename T>
using Reply = co::Co<absl::StatusOr<T>>;
template <typename F>
using EntryReply = Reply<Entry<typename F::Node>>;
template <typename F>
using OpenedReply = Reply<Opened<typename F::OpenFile>>;
template <typename F>
using CreatedReply = Reply<Created<typename F::Node, typename F::OpenFile>>;

// Names in the directory `node`.
//
// The kernel's lookup of a node counts (LookupsOf) as soon as the method that
// gives the node has ended, or has yielded it: no other coroutine of the thread
// runs in between.
//
// An NFS server asks for "..", and never for ".", which is LookupId's.
template <typename F>
concept HasLookup = requires(Call<F, dcfs::LookupRequest> call) {
  {
    call.files.Lookup(call.header, call.node, call.request)
  } -> std::same_as<EntryReply<F>>;
};
// Finds the node numbered `id`, which the kernel holds no more: an NFS client
// still has a handle of it (fs/fuse/inode.c:fuse_get_dentry, Linux v6.18). Only
// a file system that is granted kExportSupport is asked. ENOENT and ESTALE both
// give the client ESTALE. Without it: ESTALE.
template <typename F>
concept HasLookupId = requires(F &files, const Header &header, uint64_t id) {
  { files.LookupId(header, id) } -> std::same_as<EntryReply<F>>;
};
// Without one of these: EPERM.
template <typename F>
concept HasMknod = requires(Call<F, dcfs::MknodRequest> call) {
  {
    call.files.Mknod(call.header, call.node, call.request)
  } -> std::same_as<EntryReply<F>>;
};
template <typename F>
concept HasMkdir = requires(Call<F, dcfs::MkdirRequest> call) {
  {
    call.files.Mkdir(call.header, call.node, call.request)
  } -> std::same_as<EntryReply<F>>;
};
template <typename F>
concept HasSymlink = requires(Call<F, dcfs::SymlinkRequest> call) {
  {
    call.files.Symlink(call.header, call.node, call.request)
  } -> std::same_as<EntryReply<F>>;
};
// Gives `node` another name, in the directory `other_node`.
template <typename F>
concept HasLink = requires(Call<F, dcfs::LinkRequest> call) {
  {
    call.files.Link(call.header, call.node, call.other_node, call.request)
  } -> std::same_as<EntryReply<F>>;
};
template <typename F>
concept HasUnlink = requires(Call<F, dcfs::UnlinkRequest> call) {
  {
    call.files.Unlink(call.header, call.node, call.request)
  } -> std::same_as<Done>;
};
template <typename F>
concept HasRmdir = requires(Call<F, dcfs::RmdirRequest> call) {
  {
    call.files.Rmdir(call.header, call.node, call.request)
  } -> std::same_as<Done>;
};
// From the directory `node` to `other_node`.
template <typename F>
concept HasRename = requires(Call<F, dcfs::RenameRequest> call) {
  {
    call.files.Rename(call.header, call.node, call.other_node, call.request)
  } -> std::same_as<Done>;
};

// Nodes.
template <typename F>
concept HasGetattr = requires(Call<F, dcfs::GetattrRequest> call) {
  {
    call.files.Getattr(call.header, call.node, call.maybe_file, call.request)
  } -> std::same_as<Reply<AttrReply>>;
};
// Asked instead of Getattr when the program wants to know when the file was
// made. Without it Getattr is asked, and the program hears of no such time.
template <typename F>
concept HasStatx = requires(Call<F, dcfs::StatxRequest> call) {
  {
    call.files.Statx(call.header, call.node, call.maybe_file, call.request)
  } -> std::same_as<Reply<StatxReply>>;
};
// Without it: EPERM.
template <typename F>
concept HasSetattr = requires(Call<F, dcfs::SetattrRequest> call) {
  {
    call.files.Setattr(call.header, call.node, call.maybe_file, call.request)
  } -> std::same_as<Reply<AttrReply>>;
};
// Puts the target into `out` and gives its size, as readlink(2). Without it:
// EINVAL.
template <typename F>
concept HasReadlink =
    requires(Call<F, dcfs::ReadlinkRequest> call, std::span<char> out) {
      {
        call.files.Readlink(call.header, call.node, call.request, out)
      } -> std::same_as<Reply<size_t>>;
    };
// The kernel asks it only of a mount without `default_permissions`. Without it
// access(2) says yes to every program, and the kernel asks no more.
template <typename F>
concept HasAccess = requires(Call<F, dcfs::AccessRequest> call) {
  {
    call.files.Access(call.header, call.node, call.request)
  } -> std::same_as<Done>;
};
// Without it: a file system of size 0, as by libfuse (lib/fuse_lowlevel.c:
// do_statfs, libfuse 3.18.3).
template <typename F>
concept HasStatfs = requires(Call<F, dcfs::StatfsRequest> call) {
  {
    call.files.Statfs(call.header, call.node, call.request)
  } -> std::same_as<Reply<struct statvfs>>;
};
// Makes durable all that was written to the mount, whose root `node` is: a
// syncfs(2) of it or a sync(2). The kernel asks for it only if it granted
// dcfs::InitFlag::kHasSyncfs, and after the WRITEs of its dirty pages were
// answered (fs/fuse/inode.c:fuse_sync_fs_writes, Linux v7.3.9). It holds the
// mount's s_umount until the reply (fs/sync.c), so this must not wait for the
// end of the mount. Without it the program hears that all is durable.
template <typename F>
concept HasSyncfs = requires(Call<F, dcfs::SyncfsRequest> call) {
  {
    call.files.Syncfs(call.header, call.node, call.request)
  } -> std::same_as<Done>;
};

// Extended attributes. The first two are as getxattr(2) and listxattr(2): each
// puts the whole value or list into `out` and gives its size. If that is more
// than `out` has it gives ERANGE, but only the size if `out` is empty
// (put_whole.h). `out` is not the memory of `request.name`.
// Without one: EOPNOTSUPP, and the kernel asks no more, which saves a request
// for security.capability before each write.
template <typename F>
concept HasGetxattr =
    requires(Call<F, dcfs::GetxattrRequest> call, std::span<char> out) {
      {
        call.files.Getxattr(call.header, call.node, call.request, out)
      } -> std::same_as<Reply<size_t>>;
    };
template <typename F>
concept HasListxattr =
    requires(Call<F, dcfs::ListxattrRequest> call, std::span<char> out) {
      {
        call.files.Listxattr(call.header, call.node, call.request, out)
      } -> std::same_as<Reply<size_t>>;
    };
template <typename F>
concept HasSetxattr = requires(Call<F, dcfs::SetxattrRequest> call) {
  {
    call.files.Setxattr(call.header, call.node, call.request)
  } -> std::same_as<Done>;
};
template <typename F>
concept HasRemovexattr = requires(Call<F, dcfs::RemovexattrRequest> call) {
  {
    call.files.Removexattr(call.header, call.node, call.request)
  } -> std::same_as<Done>;
};

// Open files.
//
// Without it: EOPNOTSUPP.
template <typename F>
concept HasOpen = requires(Call<F, dcfs::OpenRequest> call) {
  {
    call.files.Open(call.header, call.node, call.request)
  } -> std::same_as<OpenedReply<F>>;
};
// Without it the kernel uses Mknod and Open.
//
// A file may be there after all, made since the kernel found its name absent.
// Without O_EXCL it is opened, and with O_TRUNC emptied. If
// `request.kill_suidgid`, it then has to lose setuid and setgid. The kernel of
// its own file system takes them only from a thread without CAP_FSETID: so a
// server that opens it with root's capabilities has to drop that one, or to
// take the bits itself.
template <typename F>
concept HasCreate = requires(Call<F, dcfs::CreateRequest> call) {
  {
    call.files.Create(call.header, call.node, call.request)
  } -> std::same_as<CreatedReply<F>>;
};
// Without it: EOPNOTSUPP.
template <typename F>
concept HasTmpfile = requires(Call<F, dcfs::TmpfileRequest> call) {
  {
    call.files.Tmpfile(call.header, call.node, call.request)
  } -> std::same_as<CreatedReply<F>>;
};
// Read and Write have two forms, and a file system chooses by what it has.
//
// If it makes the data, or looks at it, it takes the data: Read fills `out`,
// and Write finds it in `request.data`. If the data is in files of its own, it
// takes a transfer, which it directs to or from those files
// (fusewire/transfer.h). `request.data` is then empty. That saves a copy from
// Linux 7.3 on, for a server with CAP_SYS_ADMIN.
//
// A Read gives how many bytes it read: fewer than `out` has only at the file's
// end. Without either form: EINVAL.
template <typename F>
concept ReadsData =
    requires(Call<F, dcfs::ReadRequest> call, std::span<char> out) {
      {
        call.files.Read(call.header, call.file, call.request, out)
      } -> std::same_as<Reply<size_t>>;
    };
template <typename F>
concept ReadsByTransfer =
    requires(Call<F, dcfs::ReadRequest> call, ReadTransfer out) {
      {
        call.files.Read(call.header, call.file, call.request, out)
      } -> std::same_as<Reply<size_t>>;
    };
template <typename F>
concept WritesData = requires(Call<F, dcfs::WriteRequest> call) {
  {
    call.files.Write(call.header, call.file, call.request)
  } -> std::same_as<Reply<uint32_t>>;
};
template <typename F>
concept WritesByTransfer =
    requires(Call<F, dcfs::WriteRequest> call, WriteTransfer data) {
      {
        call.files.Write(call.header, call.file, call.request, data)
      } -> std::same_as<Reply<uint32_t>>;
    };
template <typename F>
concept HasRead = ReadsData<F> || ReadsByTransfer<F>;
template <typename F>
concept HasWrite = WritesData<F> || WritesByTransfer<F>;
// Which forms `F` has. The kernel is told of the form at the open, for reads
// and writes together, so whoever has both methods has both in the same forms.
template <typename F>
consteval bool TakesData() {
  return ReadsData<F> || WritesData<F>;
}
template <typename F>
consteval bool TakesTransfers() {
  return ReadsByTransfer<F> || WritesByTransfer<F>;
}
// Without it the kernel reads and writes.
template <typename F>
concept HasCopyFileRange = requires(Call<F, dcfs::CopyFileRangeRequest> call) {
  {
    call.files.CopyFileRange(call.header, call.file, call.other_file,
                             call.request)
  } -> std::same_as<Reply<uint64_t>>;
};
// Asked for SEEK_DATA and SEEK_HOLE. Without it a file is all data.
template <typename F>
concept HasLseek = requires(Call<F, dcfs::LseekRequest> call) {
  {
    call.files.Lseek(call.header, call.file, call.request)
  } -> std::same_as<Reply<int64_t>>;
};
// Without it: ENOTTY.
template <typename F>
concept HasIoctl = requires(Call<F, dcfs::FuseIoctlRequest> call) {
  {
    call.files.Ioctl(call.header, call.file, call.request)
  } -> std::same_as<Reply<IoctlReply>>;
};
// Without it: EOPNOTSUPP.
template <typename F>
concept HasFallocate = requires(Call<F, dcfs::FallocateRequest> call) {
  {
    call.files.Fallocate(call.header, call.file, call.request)
  } -> std::same_as<Done>;
};
// Without it: EINVAL. A program that asks for its data to be safe has to hear
// that it is not.
template <typename F>
concept HasFsync = requires(Call<F, dcfs::FsyncRequest> call) {
  {
    call.files.Fsync(call.header, call.file, call.request)
  } -> std::same_as<Done>;
};
// At a close(2), but for one of a file with Opened::no_flush, and one that the
// kernel fails itself: of an inode it has found to be bad (EIO), and the first
// after it could not write a page of the file back (ENOSPC or EIO), whichever
// open file of the inode is closed (fs/fuse/file.c:fuse_flush, Linux v6.18 and
// v7.3). Without this method the kernel asks once, and the other closes
// succeed.
template <typename F>
concept HasFlush = requires(Call<F, dcfs::FlushRequest> call) {
  {
    call.files.Flush(call.header, call.file, call.request)
  } -> std::same_as<Done>;
};
// Gets the file back, because the end of its use may have to wait, which a
// destructor must not do here. Without it the file is destroyed.
template <typename F>
concept HasRelease =
    requires(Call<F, dcfs::ReleaseRequest> call,
             absl_nonnull std::unique_ptr<typename F::OpenFile> file) {
      {
        call.files.Release(call.header, std::move(file), call.request)
      } -> std::same_as<Done>;
    };

// Locks, which come here only with dcfs::InitFlag::kPosixLocks or kFlockLocks.
// Without those flags the kernel keeps the locks of this mount itself. Without
// one of these methods, though a flag was granted: EOPNOTSUPP.
//
// Getlk gives the lock that dcfs::GetlkRequest asks for, or none.
template <typename F>
concept HasGetlk = requires(Call<F, dcfs::GetlkRequest> call) {
  {
    call.files.Getlk(call.header, call.file, call.request)
  } -> std::same_as<Reply<std::optional<dcfs::FileLock>>>;
};
// It may wait for as long as another has the lock, but for the exception at
// kSlotsOfQueue (ring_server.h). A signal cancels it as RequestServer::Serve
// says, and it must not hold the lock then.
//
// The kernel ends no lock when a program closes the file or dies. Flush ends
// the fcntl(2) locks of its `lock_owner`: such a file has no Opened::no_flush.
// A close that the kernel fails without a Flush (HasFlush) leaves them, where
// another file system would end them, until Release: that ends all that were
// taken through its open file, of any owner (fs/locks.c:locks_remove_file finds
// none, Linux v7.3.9). It comes once no dup, fork or mapping has the file.
template <typename F>
concept HasSetlk = requires(Call<F, dcfs::SetlkRequest> call) {
  {
    call.files.Setlk(call.header, call.file, call.request)
  } -> std::same_as<Done>;
};
// Which of poll(2)'s events are there now, of those that the request asks for,
// and POLLERR and POLLHUP. An error is a POLLERR. This does not wait.
//
// If `waits`, the file system calls WakePollers (notices.h) with the request's
// `kernel_handle` at the next event, whatever this gave: with EPOLLET a program
// waits though some are there. It has the handle before it looks for events, or
// it misses one that comes in between. The kernel then asks again.
//
// Without it the kernel asks once and never again, and every file is ready at
// all times, as one on a disk is.
template <typename F>
concept HasPoll = requires(Call<F, dcfs::PollRequest> call) {
  {
    call.files.Poll(call.header, call.file, call.request)
  } -> std::same_as<Reply<uint32_t>>;
};

// Open directories.
//
// Without it: EOPNOTSUPP.
template <typename F>
concept HasOpendir = requires(Call<F, dcfs::OpendirRequest> call) {
  {
    call.files.Opendir(call.header, call.node, call.request)
  } -> std::same_as<OpenedReply<F>>;
};
// Gives the entries from the request's offset on, and is dropped when the next
// one does not fit. So it goes on after a `co_yield` only if the program gets
// that entry. An error after the first entry is not seen; the program's next
// read starts there. Without it: ENOTDIR.
template <typename F>
concept HasReaddir = requires(Call<F, dcfs::ReaddirRequest> call) {
  {
    call.files.Readdir(call.header, call.file, call.request)
  } -> std::same_as<co::Generator<DirEntry>>;
};
// The same, asked of a file system that is granted kDoReaddirplus. Without it:
// ENOTDIR.
template <typename F>
concept HasReaddirplus = requires(Call<F, dcfs::ReaddirplusRequest> call) {
  {
    call.files.Readdirplus(call.header, call.file, call.request)
  } -> std::same_as<co::Generator<DirEntryPlus<typename F::Node>>>;
};
// Without it: EINVAL, as for a file.
template <typename F>
concept HasFsyncdir = requires(Call<F, dcfs::FsyncdirRequest> call) {
  {
    call.files.Fsyncdir(call.header, call.file, call.request)
  } -> std::same_as<Done>;
};
// As HasRelease.
template <typename F>
concept HasReleasedir =
    requires(Call<F, dcfs::ReleasedirRequest> call,
             absl_nonnull std::unique_ptr<typename F::OpenFile> file) {
      {
        call.files.Releasedir(call.header, std::move(file), call.request)
      } -> std::same_as<Done>;
    };

// The kernel holds `nodes` no more. This comes once for a message of the
// kernel, or for a part of a long one. A request that ForgetsFirst wants after
// the forgets waits until it has ended, unless the kernel sent the forget as a
// request of its own. So it must not wait for a request. The thread reads no
// interrupts meanwhile, so if all threads are here a signal does nothing until
// one is done. What it fails with is only logged.
//
// Another thread may have given the kernel one of them again meanwhile. A node
// whose number went to another does not come here, nor what is left when the
// connection ends.
template <typename F>
concept HasForgotten = requires(
    F &files, std::span<const absl_nonnull NodeRef<typename F::Node>> nodes) {
  { files.Forgotten(nodes) } -> std::same_as<Done>;
};

// Whether the request of `header` is to be served after every forget that the
// kernel queued before it (RequestServer::ForgetsFirst). That costs at least
// one system call. Without it: false.
template <typename F>
concept HasForgetsFirst = requires(const F &files, const Header &header) {
  { files.ForgetsFirst(header) } -> std::same_as<bool>;
};

// What the file system does beside its requests. It starts when the kernel can
// send requests, and runs as they do, on one of their threads, which it must
// not block. Other methods may run at the same moment, on other threads, and
// others be at a co_await of theirs. It may wait for descriptors of its own
// (co::OnRing) and for a co::Event that a method sets.
//
// What it fails with ends the connection and is what Connection::Serve returns.
// If the connection ends first it is cancelled, and Serve waits for it, except
// when the ring of its thread has failed. ECANCELED is no failure then.
template <typename F>
concept HasWork = requires(F &files) {
  { files.Work() } -> std::same_as<Done>;
};

// What a connection serves. `F::Node` is what it keeps for a node, and
// `F::OpenFile` for a file or directory that a program has open: any types. A
// node may be destroyed on a thread that reads the kernel's forgets, which its
// destructor must not block.
//
// A public member with the name of a method has to be that method, so that one
// with a wrong argument or result is an error and not left out. A misspelt name
// is left out all the same, and so is one with a wrong argument that is
// overloaded or a template. ServesOnly, below, finds both.
template <typename F>
concept FileSystem =
    requires {
      typename F::Node;
      typename F::OpenFile;
    } && HasLookup<F> && HasGetattr<F> &&
    // In a requires-expression, or a compiler that compares two declarations
    // with this concept makes a formula that doubles with each line.
    requires {
      requires HasLookupId<F> || !requires { &F::LookupId; };
      requires HasMknod<F> || !requires { &F::Mknod; };
      requires HasMkdir<F> || !requires { &F::Mkdir; };
      requires HasSymlink<F> || !requires { &F::Symlink; };
      requires HasLink<F> || !requires { &F::Link; };
      requires HasUnlink<F> || !requires { &F::Unlink; };
      requires HasRmdir<F> || !requires { &F::Rmdir; };
      requires HasRename<F> || !requires { &F::Rename; };
      requires HasStatx<F> || !requires { &F::Statx; };
      requires HasSetattr<F> || !requires { &F::Setattr; };
      requires HasReadlink<F> || !requires { &F::Readlink; };
      requires HasAccess<F> || !requires { &F::Access; };
      requires HasStatfs<F> || !requires { &F::Statfs; };
      requires HasSyncfs<F> || !requires { &F::Syncfs; };
      requires HasGetxattr<F> || !requires { &F::Getxattr; };
      requires HasListxattr<F> || !requires { &F::Listxattr; };
      requires HasSetxattr<F> || !requires { &F::Setxattr; };
      requires HasRemovexattr<F> || !requires { &F::Removexattr; };
      requires HasOpen<F> || !requires { &F::Open; };
      requires HasCreate<F> || !requires { &F::Create; };
      requires HasTmpfile<F> || !requires { &F::Tmpfile; };
      requires HasRead<F> || !requires { &F::Read; };
      requires HasWrite<F> || !requires { &F::Write; };
      requires !HasRead<F> || !HasWrite<F> ||
                   (ReadsData<F> == WritesData<F> &&
                    ReadsByTransfer<F> == WritesByTransfer<F>);
      requires HasCopyFileRange<F> || !requires { &F::CopyFileRange; };
      requires HasLseek<F> || !requires { &F::Lseek; };
      requires HasIoctl<F> || !requires { &F::Ioctl; };
      requires HasFallocate<F> || !requires { &F::Fallocate; };
      requires HasFsync<F> || !requires { &F::Fsync; };
      requires HasFlush<F> || !requires { &F::Flush; };
      requires HasRelease<F> || !requires { &F::Release; };
      requires HasGetlk<F> || !requires { &F::Getlk; };
      requires HasSetlk<F> || !requires { &F::Setlk; };
      requires HasPoll<F> || !requires { &F::Poll; };
      requires HasOpendir<F> || !requires { &F::Opendir; };
      requires HasReaddir<F> || !requires { &F::Readdir; };
      requires HasReaddirplus<F> || !requires { &F::Readdirplus; };
      requires HasFsyncdir<F> || !requires { &F::Fsyncdir; };
      requires HasReleasedir<F> || !requires { &F::Releasedir; };
      requires HasForgotten<F> || !requires { &F::Forgotten; };
      requires HasForgetsFirst<F> || !requires { &F::ForgetsFirst; };
      requires HasWork<F> || !requires { &F::Work; };
    };

// Whether the methods of `F` are those that `names` has and no other of the
// above. A file system says so of itself, since what is misspelt here or there
// makes it false: `static_assert(ServesOnly<Hello>({"Lookup", "Getattr"}))`.
template <FileSystem F>
consteval bool ServesOnly(std::initializer_list<std::string_view> names) {
  struct Method {
    std::string_view name;
    bool served = false;
  };
  constexpr auto kMethods = std::to_array<Method>({
      {.name = "Lookup", .served = HasLookup<F>},
      {.name = "Getattr", .served = HasGetattr<F>},
      {.name = "LookupId", .served = HasLookupId<F>},
      {.name = "Mknod", .served = HasMknod<F>},
      {.name = "Mkdir", .served = HasMkdir<F>},
      {.name = "Symlink", .served = HasSymlink<F>},
      {.name = "Link", .served = HasLink<F>},
      {.name = "Unlink", .served = HasUnlink<F>},
      {.name = "Rmdir", .served = HasRmdir<F>},
      {.name = "Rename", .served = HasRename<F>},
      {.name = "Statx", .served = HasStatx<F>},
      {.name = "Setattr", .served = HasSetattr<F>},
      {.name = "Readlink", .served = HasReadlink<F>},
      {.name = "Access", .served = HasAccess<F>},
      {.name = "Statfs", .served = HasStatfs<F>},
      {.name = "Syncfs", .served = HasSyncfs<F>},
      {.name = "Getxattr", .served = HasGetxattr<F>},
      {.name = "Listxattr", .served = HasListxattr<F>},
      {.name = "Setxattr", .served = HasSetxattr<F>},
      {.name = "Removexattr", .served = HasRemovexattr<F>},
      {.name = "Open", .served = HasOpen<F>},
      {.name = "Create", .served = HasCreate<F>},
      {.name = "Tmpfile", .served = HasTmpfile<F>},
      {.name = "Read", .served = ReadsData<F>},
      {.name = "ReadTransfer", .served = ReadsByTransfer<F>},
      {.name = "Write", .served = WritesData<F>},
      {.name = "WriteTransfer", .served = WritesByTransfer<F>},
      {.name = "CopyFileRange", .served = HasCopyFileRange<F>},
      {.name = "Lseek", .served = HasLseek<F>},
      {.name = "Ioctl", .served = HasIoctl<F>},
      {.name = "Fallocate", .served = HasFallocate<F>},
      {.name = "Fsync", .served = HasFsync<F>},
      {.name = "Flush", .served = HasFlush<F>},
      {.name = "Release", .served = HasRelease<F>},
      {.name = "Getlk", .served = HasGetlk<F>},
      {.name = "Setlk", .served = HasSetlk<F>},
      {.name = "Poll", .served = HasPoll<F>},
      {.name = "Opendir", .served = HasOpendir<F>},
      {.name = "Readdir", .served = HasReaddir<F>},
      {.name = "Readdirplus", .served = HasReaddirplus<F>},
      {.name = "Fsyncdir", .served = HasFsyncdir<F>},
      {.name = "Releasedir", .served = HasReleasedir<F>},
      {.name = "Forgotten", .served = HasForgotten<F>},
      {.name = "ForgetsFirst", .served = HasForgetsFirst<F>},
      {.name = "Work", .served = HasWork<F>},
  });
  auto is_named = [&names](const Method &method) {
    return std::ranges::find(names, method.name) != names.end();
  };
  auto is_served = [&kMethods](std::string_view name) {
    auto method = std::ranges::find(kMethods, name, &Method::name);
    return method != kMethods.end() && method->served;
  };
  return std::ranges::all_of(names, is_served) &&
         std::ranges::all_of(kMethods, [&is_named](const Method &method) {
           return !method.served || is_named(method);
         });
}

}  // namespace fusewire

#endif  // FUSEWIRE_FILE_SYSTEM_H_
