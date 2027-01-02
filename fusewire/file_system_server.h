// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Has a file system answer the requests of a connection.
#ifndef FUSEWIRE_FILE_SYSTEM_SERVER_H_
#define FUSEWIRE_FILE_SYSTEM_SERVER_H_

#include <asm-generic/errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <linux/limits.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/kernel_holds.h"
#include "fusewire/node_ref.h"
#include "fusewire/own_file.h"
#include "fusewire/replies.h"
#include "fusewire/ring_slot.h"
#include "fusewire/transfer.h"
#include "ringwork/co.h"
#include "ringwork/registered_buffer.h"

namespace fusewire {

// A request for the entries of a directory.
template <typename Request>
concept ListRequest = std::same_as<Request, dcfs::ReaddirRequest> ||
                      std::same_as<Request, dcfs::ReaddirplusRequest>;

// A request for an extended attribute, or for the list of their names.
template <typename Request>
concept XattrRequest = std::same_as<Request, dcfs::GetxattrRequest> ||
                       std::same_as<Request, dcfs::ListxattrRequest>;

// Has `file_system`, which outlives this, answer the requests of a connection,
// and keeps for it the nodes and open files that the kernel holds. It destroys
// those that are left with itself: once the connection has ended the kernel
// forgets and releases no more.
template <FileSystem F>
class FileSystemServer final : public RequestServer {
 public:
  using Node = F::Node;
  using OpenFile = F::OpenFile;

  // `root` is the node of the mount's own directory, and outlives this too.
  FileSystemServer(F &file_system, Node &root)
      : file_system_(file_system), holds_(root) {}
  ~FileSystemServer() override = default;
  FileSystemServer(const FileSystemServer &) = delete;
  FileSystemServer &operator=(const FileSystemServer &) = delete;
  FileSystemServer(FileSystemServer &&) = delete;
  FileSystemServer &operator=(FileSystemServer &&) = delete;

  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> Serve(
      SlotRequest &slot) override;
  // The same for a request that is decoded already, with its answer in `reply`.
  // Both outlive the coroutine.
  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> Answer(
      const dcfs::DecodedRequest &request, std::span<char> reply) {
    return RouteFrom<0>(request.header, request.body, reply);
  }
  co::Co<absl::Status> Forget(
      std::span<const dcfs::ForgetOne> forgets) override {
    Gone gone(holds_, forgets);
    if constexpr (HasForgotten<F>) {
      if (!gone.nodes().empty()) {
        co_return co_await file_system_.Forgotten(gone.nodes());
      }
    }
    co_return absl::OkStatus();
  }
  [[clang::coro_wrapper]] co::Co<absl::Status> Work() override {
    if constexpr (HasWork<F>) {
      return file_system_.Work();
    } else {
      return RequestServer::Work();
    }
  }
  bool zero_copy() const override { return TakesTransfers<F>(); }
  bool ForgetsFirst(const SlotRequest &slot) const override {
    if constexpr (HasForgetsFirst<F>) {
      return file_system_.ForgetsFirst(
          dcfs::DecodeRingHeader(HeaderBytes(slot)));
    } else {
      return false;
    }
  }

  // As KernelHolds::LookupsOf and ForEachNode. Any thread may call them, also a
  // method of the file system, though the walk belongs on no thread that serves
  // requests: it may be long.
  uint64_t LookupsOf(uint64_t id) const { return holds_.LookupsOf(id); }
  void ForEachNode(
      absl::FunctionRef<void(uint64_t id, Node &node, uint64_t lookups)> visit)
      const {
    holds_.ForEachNode(visit);
  }
  // Whether the file of the node numbered `id` may change with no request that
  // says so: a program has opened it for writing, the reply named a backing
  // file, and the kernel has not forgotten the node. The kernel writes the
  // backing file itself then, and a shared mapping of it may be stored to after
  // the last Release. It keeps the node until it is unmapped. So what a file
  // system knows of the file's attributes may be old while this is true, and
  // it can read them for good once the node is among those of Forgotten. True
  // from before the reply to the open is sent. Any thread may ask.
  bool MayChangeUnseen(uint64_t id) const { return holds_.MayChangeUnseen(id); }

 private:
  using Holds = KernelHolds<Node, OpenFile>;
  // The nodes that the kernel holds no more after `forgets`. Those that nobody
  // else uses are destroyed as this ends, which has a name for work.txt.
  class Gone {
   public:
    Gone(Holds &holds, std::span<const dcfs::ForgetOne> forgets)
        : nodes_(holds.Forget(forgets)) {}
    Gone(const Gone &) = delete;
    Gone &operator=(const Gone &) = delete;
    Gone(Gone &&) = delete;
    Gone &operator=(Gone &&) = delete;
    ABSL_ATTRIBUTE_NOINLINE ~Gone() = default;

    const std::vector<NodeRef<Node>> &nodes() const { return nodes_; }

   private:
    std::vector<NodeRef<Node>> nodes_;
  };
  static auto HeaderBytes(const SlotRequest &slot) {
    return std::bit_cast<std::array<char, sizeof(fuse_in_header)>>(
        slot.header());
  }
  // The size of a reply.
  using Size = absl::StatusOr<size_t>;

  // A node that the kernel holds, which stays while this does, as a method's
  // argument.
  class HeldNode {
   public:
    explicit HeldNode(absl_nonnull NodeRef<Node> node)
        : node_(std::move(node)) {}
    // NOLINTNEXTLINE(google-explicit-constructor): what this is for.
    operator Node &() const { return *node_; }

   private:
    absl_nonnull NodeRef<Node> node_;
  };
  using HeldFile = std::reference_wrapper<OpenFile>;

  // What answers each request: a method of the file system, or for one that it
  // does not have an error. ENOSYS has the kernel do without the operation from
  // then on.
  template <int kErrnum>
  using Absent = std::integral_constant<int, kErrnum>;
  static consteval auto MethodFor(std::type_identity<dcfs::GetattrRequest>) {
    return &F::Getattr;
  }
  static consteval auto MethodFor(std::type_identity<dcfs::MknodRequest>) {
    if constexpr (HasMknod<F>) {
      return &F::Mknod;
    } else {
      return Absent<EPERM>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::MkdirRequest>) {
    if constexpr (HasMkdir<F>) {
      return &F::Mkdir;
    } else {
      return Absent<EPERM>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::SymlinkRequest>) {
    if constexpr (HasSymlink<F>) {
      return &F::Symlink;
    } else {
      return Absent<EPERM>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::LinkRequest>) {
    if constexpr (HasLink<F>) {
      return &F::Link;
    } else {
      return Absent<EPERM>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::UnlinkRequest>) {
    if constexpr (HasUnlink<F>) {
      return &F::Unlink;
    } else {
      return Absent<EPERM>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::RmdirRequest>) {
    if constexpr (HasRmdir<F>) {
      return &F::Rmdir;
    } else {
      return Absent<EPERM>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::RenameRequest>) {
    if constexpr (HasRename<F>) {
      return &F::Rename;
    } else {
      return Absent<EPERM>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::StatxRequest>) {
    if constexpr (HasStatx<F>) {
      return &F::Statx;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::SetattrRequest>) {
    if constexpr (HasSetattr<F>) {
      return &F::Setattr;
    } else {
      return Absent<EPERM>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::ReadlinkRequest>) {
    if constexpr (HasReadlink<F>) {
      return &F::Readlink;
    } else {
      return Absent<EINVAL>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::AccessRequest>) {
    if constexpr (HasAccess<F>) {
      return &F::Access;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::SyncfsRequest>) {
    if constexpr (HasSyncfs<F>) {
      return &F::Syncfs;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::GetxattrRequest>) {
    if constexpr (HasGetxattr<F>) {
      return &F::Getxattr;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::ListxattrRequest>) {
    if constexpr (HasListxattr<F>) {
      return &F::Listxattr;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::SetxattrRequest>) {
    if constexpr (HasSetxattr<F>) {
      return &F::Setxattr;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(
      std::type_identity<dcfs::RemovexattrRequest>) {
    if constexpr (HasRemovexattr<F>) {
      return &F::Removexattr;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::OpenRequest>) {
    if constexpr (HasOpen<F>) {
      return &F::Open;
    } else {
      return Absent<EOPNOTSUPP>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::CreateRequest>) {
    if constexpr (HasCreate<F>) {
      return &F::Create;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::TmpfileRequest>) {
    if constexpr (HasTmpfile<F>) {
      return &F::Tmpfile;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(
      std::type_identity<dcfs::CopyFileRangeRequest>) {
    if constexpr (HasCopyFileRange<F>) {
      return &F::CopyFileRange;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::LseekRequest>) {
    if constexpr (HasLseek<F>) {
      return &F::Lseek;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::FuseIoctlRequest>) {
    if constexpr (HasIoctl<F>) {
      return &F::Ioctl;
    } else {
      return Absent<ENOTTY>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::FallocateRequest>) {
    if constexpr (HasFallocate<F>) {
      return &F::Fallocate;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::FsyncRequest>) {
    if constexpr (HasFsync<F>) {
      return &F::Fsync;
    } else {
      return Absent<EINVAL>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::FlushRequest>) {
    if constexpr (HasFlush<F>) {
      return &F::Flush;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::GetlkRequest>) {
    if constexpr (HasGetlk<F>) {
      return &F::Getlk;
    } else {
      return Absent<EOPNOTSUPP>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::SetlkRequest>) {
    if constexpr (HasSetlk<F>) {
      return &F::Setlk;
    } else {
      return Absent<EOPNOTSUPP>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::PollRequest>) {
    if constexpr (HasPoll<F>) {
      return &F::Poll;
    } else {
      return Absent<ENOSYS>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::OpendirRequest>) {
    if constexpr (HasOpendir<F>) {
      return &F::Opendir;
    } else {
      return Absent<EOPNOTSUPP>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::ReaddirRequest>) {
    if constexpr (HasReaddir<F>) {
      return &F::Readdir;
    } else {
      return Absent<ENOTDIR>();
    }
  }
  static consteval auto MethodFor(
      std::type_identity<dcfs::ReaddirplusRequest>) {
    if constexpr (HasReaddirplus<F>) {
      return &F::Readdirplus;
    } else {
      return Absent<ENOTDIR>();
    }
  }
  static consteval auto MethodFor(std::type_identity<dcfs::FsyncdirRequest>) {
    if constexpr (HasFsyncdir<F>) {
      return &F::Fsyncdir;
    } else {
      return Absent<EINVAL>();
    }
  }
  // Answers what no method does. For what no file system serves:
  static consteval auto MethodFor(
      std::type_identity<dcfs::UnsupportedRequest>) {
    return Absent<ENOSYS>();
  }
  // and for what the kernel sends only through /dev/fuse.
  static consteval auto MethodFor(std::type_identity<dcfs::InitRequest>) {
    return Absent<EIO>();
  }
  static consteval auto MethodFor(std::type_identity<dcfs::DestroyRequest>) {
    return Absent<EIO>();
  }
  static consteval auto MethodFor(
      std::type_identity<dcfs::BatchForgetRequest>) {
    return Absent<EIO>();
  }
  static consteval auto MethodFor(std::type_identity<dcfs::InterruptRequest>) {
    return Absent<EIO>();
  }

  // Has the method answer the request, with one of the coroutines below.
  template <typename Request>
  [[clang::coro_wrapper]] co::Co<Size> Route(const Header &header,
                                             const Request &request,
                                             std::span<char> out) {
    constexpr std::type_identity<Request> kRequest;
    if constexpr (requires { decltype(MethodFor(kRequest))::value; }) {
      return Just(bedrock::ErrnoToStatus(decltype(MethodFor(kRequest))::value,
                                         "an operation that is not served"));
    } else {
      return Run<MethodFor(kRequest)>(header, request, out);
    }
  }
  [[clang::coro_wrapper]] co::Co<Size> Route(const Header &header,
                                             const dcfs::ReadRequest &request,
                                             std::span<char> out);
  [[clang::coro_wrapper]] co::Co<Size> Route(const Header &header,
                                             const dcfs::WriteRequest &request,
                                             std::span<char> out);
  [[clang::coro_wrapper]] co::Co<Size> Route(const Header &header,
                                             const dcfs::LookupRequest &request,
                                             std::span<char> out);
  [[clang::coro_wrapper]] co::Co<Size> Route(const Header &header,
                                             const dcfs::StatfsRequest &request,
                                             std::span<char> out);
  [[clang::coro_wrapper]] co::Co<Size> Route(
      const Header &header, const dcfs::ReleaseRequest &request,
      std::span<char> out);
  [[clang::coro_wrapper]] co::Co<Size> Route(
      const Header &header, const dcfs::ReleasedirRequest &request,
      std::span<char> out);
  // Most forgets come through /dev/fuse. The kernel sends this one as a
  // request, and waits for a reply, when it could not use an entry of a
  // Readdirplus (fs/fuse/readdir.c:fuse_force_forget, Linux v6.18).
  [[clang::coro_wrapper]] co::Co<Size> Route(const Header &header,
                                             const dcfs::ForgetRequest &request,
                                             std::span<char>) {
    return ForgetOne({.nodeid = header.nodeid, .nlookup = request.nlookup});
  }

  // Has Route take the request, which is one of the kinds from kIndex on.
  // std::visit can't call what gives a coroutine (clang::coro_return_type).
  template <size_t kIndex>
  [[clang::coro_wrapper]] co::Co<Size> RouteFrom(const Header &header,
                                                 const dcfs::RequestBody &body,
                                                 std::span<char> out);

  // Answers `request` with the method kMethod.
  template <auto kMethod, typename Request>
  co::Co<Size> Run(const Header &header, const Request &request,
                   std::span<char> out);
  // Whether the reads and writes of the open file `handle` come with a
  // transfer.
  static bool IsByTransfer(uint64_t handle) {
    return !TakesData<F>() || (handle & kByTransfer) != 0;
  }
  // Has `into`, a transfer or a span, filled.
  co::Co<Size> RunRead(const Header &header, const dcfs::ReadRequest &request,
                       auto into);
  // Has the data of `request` written: `data` is its transfer, or nothing.
  co::Co<Size> RunWrite(const Header &header, dcfs::WriteRequest request,
                        std::span<char> out, auto... data);
  // The same for a read or a write whose data is in `pages`.
  co::Co<Size> ServePages(SlotRequest &slot,
                          co::syscalls::RegisteredBuffer pages);
  // The same for one that gives a directory's entries.
  template <auto kMethod, ListRequest Request>
  co::Co<Size> Run(const Header &header, const Request &request,
                   std::span<char> out);
  // The same for those whose method puts the reply into the slot.
  template <auto kMethod>
  co::Co<Size> Run(const Header &header, const dcfs::ReadlinkRequest &request,
                   std::span<char> out);
  template <auto kMethod, XattrRequest Request>
  co::Co<Size> Run(const Header &header, const Request &request,
                   std::span<char> out);
  co::Co<Size> RunLookupId(const Header &header,
                           const dcfs::LookupRequest &request,
                           std::span<char> out);
  // Destroys the open file `handle`.
  co::Co<Size> Drop(uint64_t handle) {
    absl::Status taken = TakeFile(handle).status();
    if (!taken.ok()) co_return taken;
    co_return size_t{0};
  }
  // Nobody sends the forget again, so it is served though it is cancelled.
  co::Co<Size> ForgetOne(dcfs::ForgetOne forget) {
    absl::Status told =
        co_await co::Shielded(Forget(bedrock::SpanOf(&forget, 1)));
    bedrock::LogIfFailed(told, "what follows a forget");
    co_return size_t{0};
  }
  // Answers without a method.
  static co::Co<Size> Just(Size size) { co_return size; }

  absl::StatusOr<HeldNode> FindNode(uint64_t id) const;
  absl::StatusOr<HeldFile> FindFile(uint64_t handle) const;
  absl::StatusOr<std::tuple<std::unique_ptr<OpenFile>>> TakeFile(
      uint64_t handle);

  // The arguments of a request's method between the header and the request:
  // what the kernel holds and names by number.
  template <typename Request>
  absl::StatusOr<std::tuple<HeldNode>> Find(const Header &header,
                                            const Request &);
  template <typename Request>
    requires std::same_as<decltype(Request::fh), uint64_t>
  absl::StatusOr<std::tuple<HeldFile>> Find(const Header &,
                                            const Request &request);
  template <typename Request>
    requires std::same_as<decltype(Request::fh), std::optional<uint64_t>>
  absl::StatusOr<std::tuple<HeldNode, OpenFile *absl_nullable>> Find(
      const Header &header, const Request &request);
  // A release may come after the forget of its node (fs/fuse/file.c:
  // fuse_prepare_release, Linux v6.18), so it is found by the file alone.
  absl::StatusOr<std::tuple<std::unique_ptr<OpenFile>>> Find(
      const Header &, const dcfs::ReleaseRequest &request) {
    return TakeFile(request.fh);
  }
  absl::StatusOr<std::tuple<std::unique_ptr<OpenFile>>> Find(
      const Header &, const dcfs::ReleasedirRequest &request) {
    return TakeFile(request.fh);
  }
  absl::StatusOr<std::tuple<HeldNode, HeldNode>> Find(
      const Header &header, const dcfs::RenameRequest &request);
  absl::StatusOr<std::tuple<HeldNode, HeldNode>> Find(
      const Header &header, const dcfs::LinkRequest &request);
  absl::StatusOr<std::tuple<HeldFile, HeldFile>> Find(
      const Header &, const dcfs::CopyFileRangeRequest &request);

  // The file type that the kernel wants of what a request has made.
  static mode_t TypeOf(const Entry<Node> &entry) {
    return entry.attr.st_mode & S_IFMT;
  }
  mode_t TypeMade(const dcfs::MknodRequest &request) const {
    return request.mode & S_IFMT;
  }
  mode_t TypeMade(const dcfs::MkdirRequest &) const { return S_IFDIR; }
  mode_t TypeMade(const dcfs::SymlinkRequest &) const { return S_IFLNK; }
  mode_t TypeMade(const dcfs::CreateRequest &) const { return S_IFREG; }
  mode_t TypeMade(const dcfs::TmpfileRequest &) const { return S_IFREG; }
  // That of the node which gets another name.
  mode_t TypeMade(const dcfs::LinkRequest &request) const {
    return holds_.TypeOf(request.oldnodeid);
  }

  // The failure of an entry with the node number of the server's own file.
  static absl::Status ReservedNumber();
  // Refuses an entry that the kernel would refuse. It says nothing of that,
  // and forgets nothing, so the server would keep the node for ever.
  static absl::Status Check(const Entry<Node> &entry);
  // The same for what `request` has made (fs/fuse/dir.c:create_new_entry and
  // fuse_create_open, Linux v6.18).
  absl::Status CheckMade(const Entry<Node> &entry, const auto &request) const;
  // Why an entry of a directory can't be given, if it can't.
  static absl::Status Check(const DirEntry &) { return absl::OkStatus(); }
  static absl::Status Check(const DirEntryPlus<Node> &entry);

  static dcfs::EntryReply Wire(const Entry<Node> &entry) {
    return {.nodeid = entry.id,
            .generation = entry.generation,
            .attr = entry.attr,
            .entry_timeout = entry.entry_timeout,
            .attr_timeout = entry.attr_timeout};
  }

  // Each of these gives holds_ what the kernel holds from the reply on, before
  // the reply is sent: the kernel may let go of it on another thread before
  // this one goes on.
  Size Hold(Entry<Node> entry, std::span<char> out);
  absl::StatusOr<dcfs::OpenReply> Hold(Opened<OpenFile> open);
  // For an open of `node` with `flags` that names this backing file.
  void NoteUnseenWrites(uint64_t node, uint32_t flags,
                        std::optional<int32_t> backing_id) {
    if (!backing_id.has_value() || (flags & O_ACCMODE) == O_RDONLY) return;
    holds_.NoteUnseenWrites(node);
  }

  // The reply to a request, from the file system's result.
  Size Answer(Entry<Node> entry, const dcfs::LookupRequest &,
              std::span<char> out) {
    RETURN_IF_ERROR(Check(entry));
    return Hold(std::move(entry), out);
  }
  Size Answer(Entry<Node> entry, const auto &request, std::span<char> out) {
    RETURN_IF_ERROR(CheckMade(entry, request));
    return Hold(std::move(entry), out);
  }
  Size Answer(Opened<OpenFile> open, const auto &, std::span<char> out) {
    ASSIGN_OR_RETURN(dcfs::OpenReply reply, Hold(std::move(open)));
    return PutBytes(dcfs::EncodeOpen(reply), out);
  }
  Size Answer(Created<Node, OpenFile> created, const auto &request,
              std::span<char> out);
  Size Answer(std::optional<dcfs::FileLock> lock,
              const dcfs::GetlkRequest &request, std::span<char> out) {
    return PutReply(lock, request, out);
  }
  template <typename Result>
  Size Answer(const Result &result, const auto &request, std::span<char> out)
    requires requires { PutReply(result, request, out); }
  {
    return PutReply(result, request, out);
  }
  Size Answer(const absl::Status &status, const auto &, std::span<char>) {
    if (!status.ok()) return Failure(status);
    return size_t{0};
  }
  template <typename T>
  Size Answer(absl::StatusOr<T> result, const auto &request,
              std::span<char> out) {
    if (!result.ok()) return Failure(result.status());
    return Answer(*std::move(result), request, out);
  }

  // Where the reply to a read of `size` bytes goes. The kernel never asks for
  // more than fits.
  static absl::StatusOr<std::span<char>> Room(uint32_t size,
                                              std::span<char> out) {
    if (size > out.size()) {
      return bedrock::ErrnoToStatus(EIO, "a read larger than its slot");
    }
    return out.first(size);
  }
  bool Add(const DirEntry &entry, dcfs::DirentWriter &writer) {
    return writer.Add(entry.name, entry.ino, entry.mode, entry.next_offset);
  }
  bool Add(const DirEntryPlus<Node> &entry, dcfs::DirentWriter &writer);
  // Whether the reply goes on behind `entry`, which it now has unless there is
  // no room for it. An error if the reply would be empty.
  absl::StatusOr<bool> Append(const auto &entry, dcfs::DirentWriter &writer);

  // Calls kMethod, which may be static.
  template <auto kMethod, typename... Args>
  [[clang::coro_wrapper]] auto CallMethod(Args &&...args) {
    if constexpr (std::is_member_function_pointer_v<decltype(kMethod)>) {
      return (file_system_.*kMethod)(std::forward<Args>(args)...);
    } else {
      return kMethod(std::forward<Args>(args)...);
    }
  }

  // In the numbers of the open files whose data goes by transfer. holds_ counts
  // up from 0, and never gets there.
  static constexpr uint64_t kByTransfer = uint64_t{1} << 63;

  F &file_system_;
  Holds holds_;
};
template <FileSystem F>
FileSystemServer(F &, typename F::Node &) -> FileSystemServer<F>;

template <FileSystem F>
auto FileSystemServer<F>::FindNode(uint64_t id) const
    -> absl::StatusOr<HeldNode> {
  NodeRef<Node> node = holds_.FindNode(id);
  if (node == nullptr) {
    return bedrock::ErrnoToStatus(ESTALE, "a node that the kernel let go of");
  }
  return HeldNode(std::move(node));
}

template <FileSystem F>
auto FileSystemServer<F>::FindFile(uint64_t handle) const
    -> absl::StatusOr<HeldFile> {
  OpenFile *file = holds_.FindOpenFile(handle & ~kByTransfer);
  if (file == nullptr) {
    return bedrock::ErrnoToStatus(EBADF, "a file that is not open");
  }
  return std::ref(*file);
}

template <FileSystem F>
auto FileSystemServer<F>::TakeFile(uint64_t handle)
    -> absl::StatusOr<std::tuple<std::unique_ptr<OpenFile>>> {
  std::unique_ptr<OpenFile> file = holds_.TakeOpenFile(handle & ~kByTransfer);
  if (file == nullptr) {
    return bedrock::ErrnoToStatus(EBADF, "a release of a file not open");
  }
  return std::tuple(std::move(file));
}

template <FileSystem F>
template <typename Request>
auto FileSystemServer<F>::Find(const Header &header, const Request &)
    -> absl::StatusOr<std::tuple<HeldNode>> {
  ASSIGN_OR_RETURN(HeldNode node, FindNode(header.nodeid));
  return std::tuple(std::move(node));
}

template <FileSystem F>
template <typename Request>
  requires std::same_as<decltype(Request::fh), uint64_t>
auto FileSystemServer<F>::Find(const Header &, const Request &request)
    -> absl::StatusOr<std::tuple<HeldFile>> {
  ASSIGN_OR_RETURN(HeldFile file, FindFile(request.fh));
  return std::tuple<HeldFile>(file);
}

template <FileSystem F>
template <typename Request>
  requires std::same_as<decltype(Request::fh), std::optional<uint64_t>>
auto FileSystemServer<F>::Find(const Header &header, const Request &request)
    -> absl::StatusOr<std::tuple<HeldNode, OpenFile *absl_nullable>> {
  ASSIGN_OR_RETURN(HeldNode node, FindNode(header.nodeid));
  OpenFile *file = nullptr;
  if (request.fh.has_value()) {
    ASSIGN_OR_RETURN(HeldFile found, FindFile(*request.fh));
    file = &found.get();
  }
  return std::tuple(std::move(node), file);
}

template <FileSystem F>
auto FileSystemServer<F>::Find(const Header &header,
                               const dcfs::RenameRequest &request)
    -> absl::StatusOr<std::tuple<HeldNode, HeldNode>> {
  ASSIGN_OR_RETURN(HeldNode from, FindNode(header.nodeid));
  ASSIGN_OR_RETURN(HeldNode to, FindNode(request.newdir));
  return std::tuple(std::move(from), std::move(to));
}

template <FileSystem F>
auto FileSystemServer<F>::Find(const Header &header,
                               const dcfs::LinkRequest &request)
    -> absl::StatusOr<std::tuple<HeldNode, HeldNode>> {
  ASSIGN_OR_RETURN(HeldNode node, FindNode(request.oldnodeid));
  ASSIGN_OR_RETURN(HeldNode parent, FindNode(header.nodeid));
  return std::tuple(std::move(node), std::move(parent));
}

template <FileSystem F>
auto FileSystemServer<F>::Find(const Header &,
                               const dcfs::CopyFileRangeRequest &request)
    -> absl::StatusOr<std::tuple<HeldFile, HeldFile>> {
  ASSIGN_OR_RETURN(HeldFile from, FindFile(request.fh_in));
  ASSIGN_OR_RETURN(HeldFile to, FindFile(request.fh_out));
  return std::tuple<HeldFile, HeldFile>(from, to);
}

template <FileSystem F>
absl::Status FileSystemServer<F>::ReservedNumber() {
  LOG_FIRST_N(ERROR, 1) << "The file system gave an entry the node number of "
                           "the server's own file, which is refused";
  return bedrock::ErrnoToStatus(EIO, "an entry with a reserved number");
}

template <FileSystem F>
absl::Status FileSystemServer<F>::Check(const Entry<Node> &entry) {
  if (entry.id == OwnFile::kNode) return ReservedNumber();
  if ((entry.id == 0) != (entry.node == nullptr)) {
    return bedrock::ErrnoToStatus(EIO, "an entry with only half of a node");
  }
  if (entry.id != 0 && HasInvalidAttributes(entry.attr)) {
    return bedrock::ErrnoToStatus(EIO, "an entry with invalid attributes");
  }
  return absl::OkStatus();
}

template <FileSystem F>
absl::Status FileSystemServer<F>::CheckMade(const Entry<Node> &entry,
                                            const auto &request) const {
  if (entry.id == 0 || entry.id == FUSE_ROOT_ID) {
    return bedrock::ErrnoToStatus(EIO, "a new name of no node, or of the root");
  }
  if (TypeOf(entry) != TypeMade(request)) {
    return bedrock::ErrnoToStatus(EIO, "a new node of another type than asked");
  }
  return Check(entry);
}

template <FileSystem F>
absl::Status FileSystemServer<F>::Check(const DirEntryPlus<Node> &entry) {
  RETURN_IF_ERROR(CheckName(entry.name));
  if (entry.entry.id == OwnFile::kNode) return ReservedNumber();
  if (entry.name != "." && entry.name != ".." &&
      (entry.entry.id == 0) != (entry.entry.node == nullptr)) {
    return bedrock::ErrnoToStatus(EIO, "an entry with only half of a node");
  }
  return absl::OkStatus();
}

template <FileSystem F>
auto FileSystemServer<F>::Hold(Entry<Node> entry, std::span<char> out) -> Size {
  ASSIGN_OR_RETURN(size_t size, PutBytes(dcfs::EncodeEntry(Wire(entry)), out));
  if (entry.node != nullptr) {
    holds_.AddLookup(entry.id, TypeOf(entry), std::move(entry.node));
  }
  return size;
}

template <FileSystem F>
absl::StatusOr<dcfs::OpenReply> FileSystemServer<F>::Hold(
    Opened<OpenFile> open) {
  if (open.file == nullptr) {
    return bedrock::ErrnoToStatus(EIO, "an open without a file");
  }
  bool by_transfer =
      TakesTransfers<F>() && (!TakesData<F>() || open.by_transfer);
  uint64_t number = holds_.AddOpenFile(std::move(open.file));
  return dcfs::OpenReply{
      .fh = by_transfer ? number | kByTransfer : number,
      .backing_id = open.backing_id,
      .no_flush = open.no_flush,
      .direct_io = open.direct_io,
      .parallel_direct_writes = open.parallel_direct_writes,
      // The kernel refuses it beside a backing file
      // (fs/fuse/iomode.c:fuse_file_passthrough_open, Linux
      // v7.3).
      .zero_copy = by_transfer && !open.backing_id.has_value(),
      .keep_listing = open.keep_listing};
}

template <FileSystem F>
auto FileSystemServer<F>::Answer(Created<Node, OpenFile> created,
                                 const auto &request, std::span<char> out)
    -> Size {
  RETURN_IF_ERROR(CheckMade(created.entry, request));
  ASSIGN_OR_RETURN(dcfs::OpenReply open, Hold(std::move(created.open)));
  dcfs::EntryReply entry = Wire(created.entry);
  holds_.AddLookup(created.entry.id, TypeOf(created.entry),
                   std::move(created.entry.node));
  NoteUnseenWrites(created.entry.id, request.flags, open.backing_id);
  return PutBytes(dcfs::EncodeCreate(entry, open), out);
}

// The kernel counts a lookup of each entry that it gets, or sends a forget for
// it, but for these two and one without a node
// (fs/fuse/readdir.c:fuse_direntplus_link, Linux v6.18).
template <FileSystem F>
bool FileSystemServer<F>::Add(const DirEntryPlus<Node> &entry,
                              dcfs::DirentWriter &writer) {
  dcfs::EntryReply reply = Wire(entry.entry);
  if (!writer.AddPlus(entry.name, reply, entry.next_offset)) return false;
  NodeRef<Node> node = entry.entry.node;
  if (reply.nodeid != 0 && node != nullptr && entry.name != "." &&
      entry.name != "..") {
    holds_.AddLookup(entry.entry.id, TypeOf(entry.entry), std::move(node));
  }
  return true;
}

template <FileSystem F>
absl::StatusOr<bool> FileSystemServer<F>::Append(const auto &entry,
                                                 dcfs::DirentWriter &writer) {
  if (absl::Status usable = Check(entry); !usable.ok()) {
    // What is written is counted, so it is the reply.
    if (writer.size() != 0) return false;
    return usable;
  }
  if (Add(entry, writer)) return true;
  // An empty reply would say that the directory has ended.
  if (writer.size() == 0) {
    return bedrock::ErrnoToStatus(EINVAL, "no room for one entry");
  }
  return false;
}

template <FileSystem F>
template <auto kMethod, typename Request>
auto FileSystemServer<F>::Run(const Header &header, const Request &request,
                              std::span<char> out) -> co::Co<Size> {
  auto held = Find(header, request);
  if (!held.ok()) co_return held.status();
  if constexpr (std::same_as<Request, dcfs::OpenRequest>) {
    absl::StatusOr<Opened<OpenFile>> opened = co_await CallMethod<kMethod>(
        header, std::get<0>(*std::move(held)), request);
    if (opened.ok()) {
      NoteUnseenWrites(header.nodeid, request.flags, opened->backing_id);
    }
    co_return Answer(std::move(opened), request, out);
  } else if constexpr (std::tuple_size_v<
                           std::remove_cvref_t<decltype(*held)>> == 1) {
    co_return Answer(co_await CallMethod<kMethod>(
                         header, std::get<0>(*std::move(held)), request),
                     request, out);
  } else {
    co_return Answer(co_await CallMethod<kMethod>(header, std::get<0>(*held),
                                                  std::get<1>(*held), request),
                     request, out);
  }
}

template <FileSystem F>
auto FileSystemServer<F>::Route(const Header &header,
                                const dcfs::ReadRequest &request,
                                std::span<char> out) -> co::Co<Size> {
  absl::StatusOr<std::span<char>> room = Room(request.size, out);
  if (!room.ok()) return Just(room.status());
  if constexpr (ReadsByTransfer<F>) {
    if (IsByTransfer(request.fh)) {
      return RunRead(header, request, ReadTransfer(*room));
    }
  }
  if constexpr (ReadsData<F>) {
    return RunRead(header, request, *room);
  } else {
    return Just(bedrock::ErrnoToStatus(EINVAL, "a file that nobody reads"));
  }
}

template <FileSystem F>
auto FileSystemServer<F>::Route(const Header &header,
                                const dcfs::WriteRequest &request,
                                std::span<char> out) -> co::Co<Size> {
  if constexpr (WritesByTransfer<F>) {
    if (IsByTransfer(request.fh)) {
      return RunWrite(header, request, out, WriteTransfer(request.data));
    }
  }
  if constexpr (WritesData<F>) {
    return RunWrite(header, request, out);
  } else {
    return Just(bedrock::ErrnoToStatus(EINVAL, "a file that nobody writes"));
  }
}

template <FileSystem F>
auto FileSystemServer<F>::RunRead(const Header &header,
                                  const dcfs::ReadRequest &request, auto into)
    -> co::Co<Size> {
  absl::StatusOr<HeldFile> file = FindFile(request.fh);
  if (!file.ok()) co_return file.status();
  absl::StatusOr<size_t> size =
      co_await file_system_.Read(header, *file, request, into);
  if (!size.ok()) co_return Failure(size.status());
  co_return CheckSize(*size, into.size());
}

template <FileSystem F>
auto FileSystemServer<F>::RunWrite(const Header &header,
                                   dcfs::WriteRequest request,
                                   std::span<char> out, auto... data)
    -> co::Co<Size> {
  absl::StatusOr<HeldFile> file = FindFile(request.fh);
  if (!file.ok()) co_return file.status();
  // Empty also where there is something to see.
  if constexpr (sizeof...(data) != 0) request.data = {};
  co_return Answer(co_await file_system_.Write(header, *file, request, data...),
                   request, out);
}

template <FileSystem F>
template <auto kMethod, ListRequest Request>
auto FileSystemServer<F>::Run(const Header &header, const Request &request,
                              std::span<char> out) -> co::Co<Size> {
  absl::StatusOr<HeldFile> file = FindFile(request.fh);
  if (!file.ok()) co_return file.status();
  absl::StatusOr<std::span<char>> room = Room(request.size, out);
  if (!room.ok()) co_return room.status();
  dcfs::DirentWriter writer(*room);
  auto entries = CallMethod<kMethod>(header, *file, request);
  while (const auto *entry = co_await entries.Next()) {
    absl::StatusOr<bool> goes_on = Append(*entry, writer);
    if (!goes_on.ok()) co_return goes_on.status();
    if (!*goes_on) co_return writer.size();
  }
  if (writer.size() == 0 && !entries.status().ok()) {
    co_return Failure(entries.status());
  }
  co_return writer.size();
}

template <FileSystem F>
template <auto kMethod>
auto FileSystemServer<F>::Run(const Header &header,
                              const dcfs::ReadlinkRequest &request,
                              std::span<char> out) -> co::Co<Size> {
  absl::StatusOr<HeldNode> node = FindNode(header.nodeid);
  if (!node.ok()) co_return node.status();
  absl::StatusOr<size_t> size =
      co_await CallMethod<kMethod>(header, *node, request, out);
  if (!size.ok()) co_return Failure(size.status());
  co_return CheckSize(*size, out.size());
}

template <FileSystem F>
template <auto kMethod, XattrRequest Request>
auto FileSystemServer<F>::Run(const Header &header, const Request &request,
                              std::span<char> out) -> co::Co<Size> {
  absl::StatusOr<HeldNode> node = FindNode(header.nodeid);
  if (!node.ok()) co_return node.status();
  absl::StatusOr<std::span<char>> room = Room(request.size, out);
  if (!room.ok()) co_return room.status();
  Request asked = request;
  // The value goes where the slot has the name. chosen: to copy a name takes a
  // nanosecond or two, and no file system has to know of this. It ends with a
  // NUL, for a system call.
  std::array<char, XATTR_NAME_MAX + 1> name = {};
  if constexpr (std::same_as<Request, dcfs::GetxattrRequest>) {
    // As the kernel (fs/xattr.c:import_xattr_name, Linux v7.3).
    if (request.name.size() > XATTR_NAME_MAX) {
      co_return bedrock::ErrnoToStatus(ERANGE, "an attribute's name");
    }
    std::ranges::copy(request.name, name.begin());
    asked.name = std::string_view(name.data(), request.name.size());
  }
  absl::StatusOr<size_t> size =
      co_await CallMethod<kMethod>(header, *node, asked, *room);
  if (!size.ok()) co_return Failure(size.status());
  if (request.size != 0) co_return CheckSize(*size, room->size());
  co_return PutBytes(dcfs::EncodeXattrSize(static_cast<uint32_t>(*size)), out);
}

template <FileSystem F>
auto FileSystemServer<F>::RunLookupId(const Header &header,
                                      const dcfs::LookupRequest &request,
                                      std::span<char> out) -> co::Co<Size> {
  co_return Answer(co_await file_system_.LookupId(header, header.nodeid),
                   request, out);
}

template <FileSystem F>
auto FileSystemServer<F>::Route(const Header &header,
                                const dcfs::LookupRequest &request,
                                std::span<char> out) -> co::Co<Size> {
  if (request.name != ".") return Run<&F::Lookup>(header, request, out);
  // The kernel asks this only when it holds the node no more. Its forget may be
  // yet to come, and the node here still.
  if constexpr (HasLookupId<F>) {
    return RunLookupId(header, request, out);
  } else {
    return Just(bedrock::ErrnoToStatus(ESTALE, "a node by its number"));
  }
}

template <FileSystem F>
auto FileSystemServer<F>::Route(const Header &header,
                                const dcfs::StatfsRequest &request,
                                std::span<char> out) -> co::Co<Size> {
  if constexpr (HasStatfs<F>) {
    return Run<&F::Statfs>(header, request, out);
  } else {
    return Just(PutReply(NoStatistics(), request, out));
  }
}

template <FileSystem F>
auto FileSystemServer<F>::Route(const Header &header,
                                const dcfs::ReleaseRequest &request,
                                std::span<char> out) -> co::Co<Size> {
  if constexpr (HasRelease<F>) {
    return Run<&F::Release>(header, request, out);
  } else {
    return Drop(request.fh);
  }
}

template <FileSystem F>
auto FileSystemServer<F>::Route(const Header &header,
                                const dcfs::ReleasedirRequest &request,
                                std::span<char> out) -> co::Co<Size> {
  if constexpr (HasReleasedir<F>) {
    return Run<&F::Releasedir>(header, request, out);
  } else {
    return Drop(request.fh);
  }
}

template <FileSystem F>
template <size_t kIndex>
auto FileSystemServer<F>::RouteFrom(const Header &header,
                                    const dcfs::RequestBody &body,
                                    std::span<char> out) -> co::Co<Size> {
  if constexpr (kIndex + 1 < std::variant_size_v<dcfs::RequestBody>) {
    if (!std::holds_alternative<
            std::variant_alternative_t<kIndex, dcfs::RequestBody>>(body)) {
      return RouteFrom<kIndex + 1>(header, body, out);
    }
  }
  return Route(header, std::get<kIndex>(body), out);
}

template <FileSystem F>
auto FileSystemServer<F>::ServePages(SlotRequest &slot,
                                     co::syscalls::RegisteredBuffer pages)
    -> co::Co<Size> {
  absl::StatusOr<dcfs::DecodedRequest> decoded =
      slot.header().opcode == FUSE_WRITE
          ? dcfs::DecodeZeroCopyWrite(HeaderBytes(slot), slot.op_header(),
                                      pages.size)
          : dcfs::DecodeRingRequest(HeaderBytes(slot), slot.op_header(),
                                    slot.payload());
  if (!decoded.ok()) co_return decoded.status();
  if constexpr (ReadsByTransfer<F>) {
    if (const auto *read = std::get_if<dcfs::ReadRequest>(&decoded->body)) {
      co_return co_await RunRead(decoded->header, *read, ReadTransfer(pages));
    }
  }
  if constexpr (WritesByTransfer<F>) {
    if (const auto *write = std::get_if<dcfs::WriteRequest>(&decoded->body)) {
      co_return co_await RunWrite(decoded->header, *write, slot.reply_payload(),
                                  WriteTransfer(pages));
    }
  }
  co_return bedrock::ErrnoToStatus(EINVAL, "pages that no method serves");
}

template <FileSystem F>
auto FileSystemServer<F>::Serve(SlotRequest &slot) -> co::Co<Size> {
  if constexpr (TakesTransfers<F>()) {
    if (std::optional<co::syscalls::RegisteredBuffer> pages = slot.pages();
        pages.has_value()) {
      return ServePages(slot, *pages);
    }
  }
  const absl::StatusOr<dcfs::DecodedRequest> &decoded = slot.Decode();
  if (!decoded.ok()) return Just(decoded.status());
  return Answer(*decoded, slot.reply_payload());
}

}  // namespace fusewire

#endif  // FUSEWIRE_FILE_SYSTEM_SERVER_H_
