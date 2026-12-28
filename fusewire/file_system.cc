// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/file_system.h"

#include <asm-generic/errno.h>
#include <linux/fuse.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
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
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include "absl/base/nullability.h"
#include "absl/functional/overload.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/types/optional_ref.h"
#include "bedrock/status.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/kernel_holds.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"

namespace fusewire {
namespace {

using Header = dcfs::RequestHeader;

// Puts a reply into the slot, over the request, and gives its size.
absl::StatusOr<size_t> Put(std::span<const char> reply, std::span<char> out) {
  if (reply.size() > out.size()) {
    return bedrock::ErrnoToStatus(EIO, "a reply larger than its slot");
  }
  std::ranges::copy(reply, out.begin());
  return reply.size();
}

// The reply of each type of result.
absl::StatusOr<size_t> Encode(const AttrReply &reply, const auto &,
                              std::span<char> out) {
  return Put(dcfs::EncodeAttr(reply.attr, reply.timeout), out);
}
absl::StatusOr<size_t> Encode(const StatxReply &reply, const auto &,
                              std::span<char> out) {
  return Put(dcfs::EncodeStatx(reply.attr, reply.birth_time, reply.timeout),
             out);
}
absl::StatusOr<size_t> Encode(const struct statvfs &stats, const auto &,
                              std::span<char> out) {
  return Put(dcfs::EncodeStatfs(stats), out);
}
absl::StatusOr<size_t> Encode(uint32_t written, const dcfs::WriteRequest &,
                              std::span<char> out) {
  return Put(dcfs::EncodeWritten(written), out);
}
absl::StatusOr<size_t> Encode(uint32_t events, const dcfs::PollRequest &,
                              std::span<char> out) {
  return Put(dcfs::EncodePoll(events), out);
}
absl::StatusOr<size_t> Encode(uint64_t copied,
                              const dcfs::CopyFileRangeRequest &request,
                              std::span<char> out) {
  return Put(dcfs::EncodeCopied(request.width, copied), out);
}
absl::StatusOr<size_t> Encode(int64_t offset, const dcfs::LseekRequest &,
                              std::span<char> out) {
  return Put(dcfs::EncodeLseek(offset), out);
}
absl::StatusOr<size_t> Encode(const IoctlReply &reply,
                              const dcfs::FuseIoctlRequest &request,
                              std::span<char> out) {
  if (reply.out.size() > request.out_size) {
    return bedrock::ErrnoToStatus(EIO, "an ioctl's reply larger than asked");
  }
  return Put(dcfs::EncodeIoctl(reply.result, reply.out), out);
}
absl::StatusOr<size_t> Encode(const std::string &target,
                              const dcfs::ReadlinkRequest &,
                              std::span<char> out) {
  return Put(target, out);
}

// getxattr(2)'s and listxattr(2)'s rule for a program's buffer of `size`.
absl::StatusOr<size_t> EncodeSized(std::string_view value, uint32_t size,
                                   std::span<char> out) {
  if (size == 0) {
    return Put(dcfs::EncodeXattrSize(static_cast<uint32_t>(value.size())), out);
  }
  if (value.size() > size) return bedrock::ErrnoToStatus(ERANGE, "xattr");
  return Put(value, out);
}
absl::StatusOr<size_t> Encode(const std::string &value,
                              const dcfs::GetxattrRequest &request,
                              std::span<char> out) {
  return EncodeSized(value, request.size, out);
}
absl::StatusOr<size_t> Encode(const std::string &list,
                              const dcfs::ListxattrRequest &request,
                              std::span<char> out) {
  return EncodeSized(list, request.size, out);
}

// The answer to a program whose request `failed`.
absl::Status Failure(const absl::Status &failed) {
  std::optional<dcfs::ReplyError> error =
      dcfs::ReplyError::IfError(bedrock::StatusToErrno(failed));
  return bedrock::ErrnoToStatus(error.has_value() ? error->errnum() : EIO,
                                "a file system's answer");
}

mode_t TypeOf(const Entry &entry) { return entry.attr.st_mode & S_IFMT; }

// Whether the kernel refuses an entry with these attributes
// (fs/fuse/dir.c:fuse_invalid_attr, Linux v6.18).
bool HasInvalidAttributes(const Entry &entry) {
  switch (TypeOf(entry)) {
    case S_IFREG:
    case S_IFDIR:
    case S_IFLNK:
    case S_IFCHR:
    case S_IFBLK:
    case S_IFIFO:
    case S_IFSOCK:
      return entry.attr.st_size < 0;
    default:
      return true;
  }
}

// The file type that the kernel wants of what a request has made.
mode_t TypeMade(const KernelHolds &, const dcfs::MknodRequest &request) {
  return request.mode & S_IFMT;
}
mode_t TypeMade(const KernelHolds &, const dcfs::MkdirRequest &) {
  return S_IFDIR;
}
mode_t TypeMade(const KernelHolds &, const dcfs::SymlinkRequest &) {
  return S_IFLNK;
}
mode_t TypeMade(const KernelHolds &, const dcfs::CreateRequest &) {
  return S_IFREG;
}
mode_t TypeMade(const KernelHolds &, const dcfs::TmpfileRequest &) {
  return S_IFREG;
}
// That of the node which gets another name.
mode_t TypeMade(const KernelHolds &holds, const dcfs::LinkRequest &request) {
  return holds.TypeOf(request.oldnodeid);
}

// Refuses an entry that the kernel would refuse. It says nothing of that, and
// forgets nothing, so the server would keep the node for ever.
absl::Status Check(const Entry &entry) {
  if ((entry.id == 0) != (entry.node == nullptr)) {
    return bedrock::ErrnoToStatus(EIO, "an entry with only half of a node");
  }
  if (entry.id != 0 && HasInvalidAttributes(entry)) {
    return bedrock::ErrnoToStatus(EIO, "an entry with invalid attributes");
  }
  return absl::OkStatus();
}
// The same for what `request` has made (fs/fuse/dir.c:create_new_entry and
// fuse_create_open, Linux v6.18).
absl::Status CheckMade(const KernelHolds &holds, const Entry &entry,
                       const auto &request) {
  if (entry.id == 0 || entry.id == FUSE_ROOT_ID) {
    return bedrock::ErrnoToStatus(EIO, "a new name of no node, or of the root");
  }
  if (TypeOf(entry) != TypeMade(holds, request)) {
    return bedrock::ErrnoToStatus(EIO, "a new node of another type than asked");
  }
  return Check(entry);
}

dcfs::EntryReply WireEntry(const Entry &entry) {
  return {.nodeid = entry.id,
          .generation = entry.generation,
          .attr = entry.attr,
          .entry_timeout = entry.entry_timeout,
          .attr_timeout = entry.attr_timeout};
}

// Each of these gives `holds` what the kernel holds from the reply on, before
// the reply is sent: the kernel may let go of it on another thread before this
// one goes on.
absl::StatusOr<size_t> Hold(KernelHolds &holds, Entry entry,
                            std::span<char> out) {
  ASSIGN_OR_RETURN(size_t size, Put(dcfs::EncodeEntry(WireEntry(entry)), out));
  if (entry.node != nullptr) {
    holds.AddLookup(entry.id, TypeOf(entry), std::move(entry.node));
  }
  return size;
}
absl::StatusOr<dcfs::OpenReply> Hold(KernelHolds &holds, Opened open) {
  if (open.file == nullptr) {
    return bedrock::ErrnoToStatus(EIO, "an open without a file");
  }
  return dcfs::OpenReply{.fh = holds.AddOpenFile(std::move(open.file)),
                         .backing_id = open.backing_id,
                         .no_flush = open.no_flush};
}

// The reply to a request, from the file system's result.
absl::StatusOr<size_t> Answer(KernelHolds &holds, Entry entry,
                              const dcfs::LookupRequest &,
                              std::span<char> out) {
  RETURN_IF_ERROR(Check(entry));
  return Hold(holds, std::move(entry), out);
}
absl::StatusOr<size_t> Answer(KernelHolds &holds, Entry entry,
                              const auto &request, std::span<char> out) {
  RETURN_IF_ERROR(CheckMade(holds, entry, request));
  return Hold(holds, std::move(entry), out);
}
absl::StatusOr<size_t> Answer(KernelHolds &holds, Opened open, const auto &,
                              std::span<char> out) {
  ASSIGN_OR_RETURN(dcfs::OpenReply reply, Hold(holds, std::move(open)));
  return Put(dcfs::EncodeOpen(reply), out);
}
absl::StatusOr<size_t> Answer(KernelHolds &holds, Created created,
                              const auto &request, std::span<char> out) {
  RETURN_IF_ERROR(CheckMade(holds, created.entry, request));
  ASSIGN_OR_RETURN(dcfs::OpenReply open, Hold(holds, std::move(created.open)));
  dcfs::EntryReply entry = WireEntry(created.entry);
  holds.AddLookup(created.entry.id, TypeOf(created.entry),
                  std::move(created.entry.node));
  return Put(dcfs::EncodeCreate(entry, open), out);
}
absl::StatusOr<size_t> Answer(KernelHolds &,
                              absl::optional_ref<const dcfs::FileLock> lock,
                              const dcfs::GetlkRequest &, std::span<char> out) {
  return Put(dcfs::EncodeLock(lock), out);
}
template <typename Result>
absl::StatusOr<size_t> Answer(KernelHolds &, const Result &result,
                              const auto &request, std::span<char> out)
  requires requires { Encode(result, request, out); }
{
  return Encode(result, request, out);
}

// A node that the kernel holds, which stays while this does, as a method's
// argument.
class HeldNode {
 public:
  explicit HeldNode(absl_nonnull std::shared_ptr<Node> node)
      : node_(std::move(node)) {}
  // NOLINTNEXTLINE(google-explicit-constructor): what this is for.
  operator Node &() const { return *node_; }

 private:
  absl_nonnull std::shared_ptr<Node> node_;
};

absl::StatusOr<HeldNode> FindNode(const KernelHolds &holds, uint64_t id) {
  std::shared_ptr<Node> node = holds.FindNode(id);
  if (node == nullptr) {
    return bedrock::ErrnoToStatus(ESTALE, "a node that the kernel let go of");
  }
  return HeldNode(std::move(node));
}
absl::StatusOr<std::reference_wrapper<OpenFile>> FindFile(
    const KernelHolds &holds, uint64_t handle) {
  OpenFile *file = holds.FindOpenFile(handle);
  if (file == nullptr) {
    return bedrock::ErrnoToStatus(EBADF, "a file that is not open");
  }
  return std::ref(*file);
}

// The arguments of a request's method between the header and the request: what
// the kernel holds and names by number.
template <typename Request>
auto Find(KernelHolds &holds, const Header &header, const Request &)
    -> absl::StatusOr<std::tuple<HeldNode>> {
  ASSIGN_OR_RETURN(HeldNode node, FindNode(holds, header.nodeid));
  return std::tuple(std::move(node));
}
template <typename Request>
  requires std::same_as<decltype(Request::fh), uint64_t>
auto Find(KernelHolds &holds, const Header &, const Request &request)
    -> absl::StatusOr<std::tuple<std::reference_wrapper<OpenFile>>> {
  ASSIGN_OR_RETURN(std::reference_wrapper<OpenFile> file,
                   FindFile(holds, request.fh));
  return std::tuple(file);
}
template <typename Request>
  requires std::same_as<decltype(Request::fh), std::optional<uint64_t>>
auto Find(KernelHolds &holds, const Header &header, const Request &request)
    -> absl::StatusOr<std::tuple<HeldNode, OpenFile *absl_nullable>> {
  ASSIGN_OR_RETURN(HeldNode node, FindNode(holds, header.nodeid));
  OpenFile *file = nullptr;
  if (request.fh.has_value()) {
    ASSIGN_OR_RETURN(std::reference_wrapper<OpenFile> found,
                     FindFile(holds, *request.fh));
    file = &found.get();
  }
  return std::tuple(std::move(node), file);
}
// A release may come after the forget of its node (fs/fuse/file.c:
// fuse_prepare_release, Linux v6.18), so it is found by the file alone.
absl::StatusOr<std::tuple<std::unique_ptr<OpenFile>>> TakeFile(
    KernelHolds &holds, uint64_t handle) {
  std::unique_ptr<OpenFile> file = holds.TakeOpenFile(handle);
  if (file == nullptr) {
    return bedrock::ErrnoToStatus(EBADF, "a release of a file not open");
  }
  return std::tuple(std::move(file));
}
absl::StatusOr<std::tuple<std::unique_ptr<OpenFile>>> Find(
    KernelHolds &holds, const Header &, const dcfs::ReleaseRequest &request) {
  return TakeFile(holds, request.fh);
}
absl::StatusOr<std::tuple<std::unique_ptr<OpenFile>>> Find(
    KernelHolds &holds, const Header &,
    const dcfs::ReleasedirRequest &request) {
  return TakeFile(holds, request.fh);
}
absl::StatusOr<std::tuple<HeldNode, HeldNode>> Find(
    KernelHolds &holds, const Header &header,
    const dcfs::RenameRequest &request) {
  ASSIGN_OR_RETURN(HeldNode from, FindNode(holds, header.nodeid));
  ASSIGN_OR_RETURN(HeldNode to, FindNode(holds, request.newdir));
  return std::tuple(std::move(from), std::move(to));
}
absl::StatusOr<std::tuple<HeldNode, HeldNode>> Find(
    KernelHolds &holds, const Header &header,
    const dcfs::LinkRequest &request) {
  ASSIGN_OR_RETURN(HeldNode node, FindNode(holds, request.oldnodeid));
  ASSIGN_OR_RETURN(HeldNode parent, FindNode(holds, header.nodeid));
  return std::tuple(std::move(node), std::move(parent));
}
absl::StatusOr<std::tuple<std::reference_wrapper<OpenFile>,
                          std::reference_wrapper<OpenFile>>>
Find(KernelHolds &holds, const Header &,
     const dcfs::CopyFileRangeRequest &request) {
  ASSIGN_OR_RETURN(std::reference_wrapper<OpenFile> from,
                   FindFile(holds, request.fh_in));
  ASSIGN_OR_RETURN(std::reference_wrapper<OpenFile> to,
                   FindFile(holds, request.fh_out));
  return std::tuple(from, to);
}

// Where the reply to a read of `size` bytes goes. The kernel never asks for
// more than fits.
absl::StatusOr<std::span<char>> Room(uint32_t size, std::span<char> out) {
  if (size > out.size()) {
    return bedrock::ErrnoToStatus(EIO, "a read larger than its slot");
  }
  return out.first(size);
}

bool Add(KernelHolds &, const DirEntry &entry, dcfs::DirentWriter &writer) {
  return writer.Add(entry.name, entry.ino, entry.mode, entry.next_offset);
}
// Whether the reply ends with this entry, since a kernel that refuses its name
// links and forgets nothing from there on (Linux 6.14,
// fs/fuse/readdir.c:parse_dirplusfile). The entry goes without its node.
bool IsLast(const DirEntry &) { return false; }
bool IsLast(const DirEntryPlus &entry) {
  return entry.name.size() > dcfs::kLongestNameEverywhere;
}
// The kernel counts a lookup of each entry that it gets, or sends a forget for
// it, but for these two and one without a node
// (fs/fuse/readdir.c:fuse_direntplus_link, Linux v6.18).
bool Add(KernelHolds &holds, const DirEntryPlus &entry,
         dcfs::DirentWriter &writer) {
  dcfs::EntryReply reply = WireEntry(entry.entry);
  if (IsLast(entry)) reply.nodeid = 0;
  if (!writer.AddPlus(entry.name, reply, entry.next_offset)) return false;
  std::shared_ptr<Node> node = entry.entry.node;
  if (reply.nodeid != 0 && node != nullptr && entry.name != "." &&
      entry.name != "..") {
    holds.AddLookup(entry.entry.id, TypeOf(entry.entry), std::move(node));
  }
  return true;
}
// Why an entry can't be given, if it can't. After a name that the kernel
// refuses it neither links nor forgets that entry and those that follow
// (fs/fuse/readdir.c:parse_dirplusfile, Linux v6.18).
absl::Status Check(const DirEntry &) { return absl::OkStatus(); }
absl::Status Check(const DirEntryPlus &entry) {
  if (entry.name.empty() || entry.name.size() > dcfs::kLongestName ||
      absl::StrContains(entry.name, '/')) {
    return bedrock::ErrnoToStatus(EIO, "an entry with an invalid name");
  }
  if (entry.name != "." && entry.name != ".." &&
      (entry.entry.id == 0) != (entry.entry.node == nullptr)) {
    return bedrock::ErrnoToStatus(EIO, "an entry with only half of a node");
  }
  return absl::OkStatus();
}

// Whether the reply goes on behind `entry`, which it now has unless there is no
// room for it. An error if the reply would be empty.
template <typename EntryType>
absl::StatusOr<bool> Append(KernelHolds &holds, const EntryType &entry,
                            dcfs::DirentWriter &writer) {
  if (absl::Status usable = Check(entry); !usable.ok()) {
    // What is written is counted, so it is the reply.
    if (writer.size() != 0) return false;
    return usable;
  }
  if (Add(holds, entry, writer)) return !IsLast(entry);
  // An empty reply would say that the directory has ended.
  if (writer.size() == 0) {
    return bedrock::ErrnoToStatus(EINVAL, "no room for one entry");
  }
  return false;
}

// Answers a request with one method of the file system.
class Handler {
 public:
  Handler(const Handler &) = delete;
  Handler &operator=(const Handler &) = delete;
  Handler(Handler &&) = delete;
  Handler &operator=(Handler &&) = delete;
  constexpr virtual ~Handler() = default;

  virtual co::Co<absl::StatusOr<size_t>> Run(
      FileSystem &file_system, KernelHolds &holds,
      const dcfs::DecodedRequest &decoded, std::span<char> out) const = 0;

 protected:
  constexpr Handler() = default;
};

// The Handler of kMethod, whose type says which request it takes and how its
// result becomes the reply.
template <auto kMethod>
class With;

// Of a method that gives a status, or something or a status.
template <auto kMethod, typename Request>
class WithResult : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &file_system,
                                     KernelHolds &holds,
                                     const dcfs::DecodedRequest &decoded,
                                     std::span<char> out) const override {
    const auto &request = std::get<Request>(decoded.body);
    auto held = Find(holds, decoded.header, request);
    if (!held.ok()) co_return held.status();
    if constexpr (std::tuple_size_v<std::remove_cvref_t<decltype(*held)>> ==
                  1) {
      co_return Reply(
          holds,
          co_await (file_system.*kMethod)(
              decoded.header, std::get<0>(*std::move(held)), request),
          request, out);
    } else {
      co_return Reply(
          holds,
          co_await (file_system.*kMethod)(decoded.header, std::get<0>(*held),
                                          std::get<1>(*held), request),
          request, out);
    }
  }

 private:
  static absl::StatusOr<size_t> Reply(KernelHolds &, const absl::Status &status,
                                      const Request &, std::span<char>) {
    if (!status.ok()) return Failure(status);
    return size_t{0};
  }
  template <typename T>
  static absl::StatusOr<size_t> Reply(KernelHolds &holds,
                                      absl::StatusOr<T> result,
                                      const Request &request,
                                      std::span<char> out) {
    if (!result.ok()) return Failure(result.status());
    return Answer(holds, *std::move(result), request, out);
  }
};
template <typename Request, typename Result, typename Held,
          co::Co<Result> (FileSystem::*kMethod)(const Header &, Held,
                                                const Request &)>
class With<kMethod> final : public WithResult<kMethod, Request> {};
template <typename Request, typename Result, typename First, typename Second,
          co::Co<Result> (FileSystem::*kMethod)(const Header &, First, Second,
                                                const Request &)>
class With<kMethod> final : public WithResult<kMethod, Request> {};

template <>
class With<&FileSystem::Lookup> final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &file_system,
                                     KernelHolds &holds,
                                     const dcfs::DecodedRequest &decoded,
                                     std::span<char> out) const override {
    const auto &request = std::get<dcfs::LookupRequest>(decoded.body);
    absl::StatusOr<Entry> entry = Entry();
    if (request.name == ".") {
      // The kernel asks this only when it holds the node no more. Its forget
      // may be yet to come, and the node here still.
      entry =
          co_await file_system.LookupId(decoded.header, decoded.header.nodeid);
    } else {
      absl::StatusOr<HeldNode> parent = FindNode(holds, decoded.header.nodeid);
      if (!parent.ok()) co_return parent.status();
      entry = co_await file_system.Lookup(decoded.header, *parent, request);
    }
    if (!entry.ok()) co_return Failure(entry.status());
    co_return Answer(holds, *std::move(entry), request, out);
  }
};

template <>
class With<&FileSystem::Read> final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &file_system,
                                     KernelHolds &holds,
                                     const dcfs::DecodedRequest &decoded,
                                     std::span<char> out) const override {
    const auto &request = std::get<dcfs::ReadRequest>(decoded.body);
    absl::StatusOr<std::reference_wrapper<OpenFile>> file =
        FindFile(holds, request.fh);
    if (!file.ok()) co_return file.status();
    absl::StatusOr<std::span<char>> room = Room(request.size, out);
    if (!room.ok()) co_return room.status();
    absl::StatusOr<size_t> size =
        co_await file_system.Read(decoded.header, *file, request, *room);
    if (!size.ok()) co_return Failure(size.status());
    if (*size > room->size()) {
      co_return bedrock::ErrnoToStatus(EIO, "a read of more than was asked");
    }
    co_return *size;
  }
};

template <typename Request, typename EntryType,
          co::Generator<EntryType> (FileSystem::*kMethod)(
              const Header &, OpenFile &, const Request &)>
class With<kMethod> final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &file_system,
                                     KernelHolds &holds,
                                     const dcfs::DecodedRequest &decoded,
                                     std::span<char> out) const override {
    const auto &request = std::get<Request>(decoded.body);
    absl::StatusOr<std::reference_wrapper<OpenFile>> file =
        FindFile(holds, request.fh);
    if (!file.ok()) co_return file.status();
    absl::StatusOr<std::span<char>> room = Room(request.size, out);
    if (!room.ok()) co_return room.status();
    dcfs::DirentWriter writer(*room);
    co::Generator<EntryType> entries =
        (file_system.*kMethod)(decoded.header, *file, request);
    while (const EntryType *entry = co_await entries.Next()) {
      absl::StatusOr<bool> goes_on = Append(holds, *entry, writer);
      if (!goes_on.ok()) co_return goes_on.status();
      if (!*goes_on) co_return writer.size();
    }
    if (writer.size() == 0 && !entries.status().ok()) {
      co_return Failure(entries.status());
    }
    co_return writer.size();
  }
};

template <auto kMethod>
constexpr With<kMethod> kWith;

// For what no file system serves. The kernel asks no more for it.
class Unsupported final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &, KernelHolds &,
                                     const dcfs::DecodedRequest &,
                                     std::span<char>) const override {
    co_return bedrock::ErrnoToStatus(ENOSYS, "an operation that is not served");
  }
};
constexpr Unsupported kUnsupported;

// Most forgets come through /dev/fuse. The kernel sends this one as a request,
// and waits for a reply, when it could not use an entry of a Readdirplus
// (fs/fuse/readdir.c:fuse_force_forget, Linux v6.18).
class ForgetOfARing final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &, KernelHolds &holds,
                                     const dcfs::DecodedRequest &decoded,
                                     std::span<char>) const override {
    dcfs::ForgetOne forget = {
        .nodeid = decoded.header.nodeid,
        .nlookup = std::get<dcfs::ForgetRequest>(decoded.body).nlookup};
    holds.Forget(std::span(&forget, 1));
    co_return size_t{0};
  }
};
constexpr ForgetOfARing kForgetOfARing;

// For what the kernel sends only through /dev/fuse.
class NotOfARing final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &, KernelHolds &,
                                     const dcfs::DecodedRequest &,
                                     std::span<char>) const override {
    co_return bedrock::ErrnoToStatus(EIO, "a request that no ring gets");
  }
};

constexpr NotOfARing kNotOfARing;

const Handler &HandlerOf(const FileSystem &file_system,
                         const dcfs::RequestBody &body) {
  return std::visit(
      absl::Overload{[](const dcfs::LookupRequest &) -> const Handler & {
                       return kWith<&FileSystem::Lookup>;
                     },
                     [](const dcfs::MknodRequest &) -> const Handler & {
                       return kWith<&FileSystem::Mknod>;
                     },
                     [](const dcfs::MkdirRequest &) -> const Handler & {
                       return kWith<&FileSystem::Mkdir>;
                     },
                     [](const dcfs::SymlinkRequest &) -> const Handler & {
                       return kWith<&FileSystem::Symlink>;
                     },
                     [](const dcfs::LinkRequest &) -> const Handler & {
                       return kWith<&FileSystem::Link>;
                     },
                     [](const dcfs::UnlinkRequest &) -> const Handler & {
                       return kWith<&FileSystem::Unlink>;
                     },
                     [](const dcfs::RmdirRequest &) -> const Handler & {
                       return kWith<&FileSystem::Rmdir>;
                     },
                     [](const dcfs::RenameRequest &) -> const Handler & {
                       return kWith<&FileSystem::Rename>;
                     },
                     [](const dcfs::GetattrRequest &) -> const Handler & {
                       return kWith<&FileSystem::Getattr>;
                     },
                     [](const dcfs::StatxRequest &) -> const Handler & {
                       return kWith<&FileSystem::Statx>;
                     },
                     [](const dcfs::SetattrRequest &) -> const Handler & {
                       return kWith<&FileSystem::Setattr>;
                     },
                     [](const dcfs::ReadlinkRequest &) -> const Handler & {
                       return kWith<&FileSystem::Readlink>;
                     },
                     [](const dcfs::AccessRequest &) -> const Handler & {
                       return kWith<&FileSystem::Access>;
                     },
                     [](const dcfs::SyncfsRequest &) -> const Handler & {
                       return kWith<&FileSystem::Syncfs>;
                     },
                     [](const dcfs::StatfsRequest &) -> const Handler & {
                       return kWith<&FileSystem::Statfs>;
                     },
                     [](const dcfs::GetxattrRequest &) -> const Handler & {
                       return kWith<&FileSystem::Getxattr>;
                     },
                     [](const dcfs::ListxattrRequest &) -> const Handler & {
                       return kWith<&FileSystem::Listxattr>;
                     },
                     [](const dcfs::SetxattrRequest &) -> const Handler & {
                       return kWith<&FileSystem::Setxattr>;
                     },
                     [](const dcfs::RemovexattrRequest &) -> const Handler & {
                       return kWith<&FileSystem::Removexattr>;
                     },
                     [](const dcfs::OpenRequest &) -> const Handler & {
                       return kWith<&FileSystem::Open>;
                     },
                     [](const dcfs::CreateRequest &) -> const Handler & {
                       return kWith<&FileSystem::Create>;
                     },
                     [](const dcfs::TmpfileRequest &) -> const Handler & {
                       return kWith<&FileSystem::Tmpfile>;
                     },
                     [](const dcfs::ReadRequest &) -> const Handler & {
                       return kWith<&FileSystem::Read>;
                     },
                     [](const dcfs::WriteRequest &) -> const Handler & {
                       return kWith<&FileSystem::Write>;
                     },
                     [](const dcfs::CopyFileRangeRequest &) -> const Handler & {
                       return kWith<&FileSystem::CopyFileRange>;
                     },
                     [](const dcfs::LseekRequest &) -> const Handler & {
                       return kWith<&FileSystem::Lseek>;
                     },
                     [](const dcfs::FuseIoctlRequest &) -> const Handler & {
                       return kWith<&FileSystem::Ioctl>;
                     },
                     [](const dcfs::FallocateRequest &) -> const Handler & {
                       return kWith<&FileSystem::Fallocate>;
                     },
                     [](const dcfs::FsyncRequest &) -> const Handler & {
                       return kWith<&FileSystem::Fsync>;
                     },
                     [](const dcfs::FlushRequest &) -> const Handler & {
                       return kWith<&FileSystem::Flush>;
                     },
                     [](const dcfs::ReleaseRequest &) -> const Handler & {
                       return kWith<&FileSystem::Release>;
                     },
                     [](const dcfs::GetlkRequest &) -> const Handler & {
                       return kWith<&FileSystem::Getlk>;
                     },
                     [](const dcfs::SetlkRequest &) -> const Handler & {
                       return kWith<&FileSystem::Setlk>;
                     },
                     [&](const dcfs::PollRequest &) -> const Handler & {
                       if (!file_system.Polls()) return kUnsupported;
                       return kWith<&FileSystem::Poll>;
                     },
                     [](const dcfs::OpendirRequest &) -> const Handler & {
                       return kWith<&FileSystem::Opendir>;
                     },
                     [](const dcfs::ReaddirRequest &) -> const Handler & {
                       return kWith<&FileSystem::Readdir>;
                     },
                     [](const dcfs::ReaddirplusRequest &) -> const Handler & {
                       return kWith<&FileSystem::Readdirplus>;
                     },
                     [](const dcfs::FsyncdirRequest &) -> const Handler & {
                       return kWith<&FileSystem::Fsyncdir>;
                     },
                     [](const dcfs::ReleasedirRequest &) -> const Handler & {
                       return kWith<&FileSystem::Releasedir>;
                     },
                     [](const dcfs::UnsupportedRequest &) -> const Handler & {
                       return kUnsupported;
                     },
                     [](const dcfs::InitRequest &) -> const Handler & {
                       return kNotOfARing;
                     },
                     [](const dcfs::DestroyRequest &) -> const Handler & {
                       return kNotOfARing;
                     },
                     [](const dcfs::ForgetRequest &) -> const Handler & {
                       return kForgetOfARing;
                     },
                     [](const dcfs::BatchForgetRequest &) -> const Handler & {
                       return kNotOfARing;
                     },
                     [](const dcfs::InterruptRequest &) -> const Handler & {
                       return kNotOfARing;
                     }},
      body);
}

}  // namespace

FileSystem::~FileSystem() = default;

co::Co<absl::StatusOr<size_t>> FileSystemServer::Serve(RingSlot &slot) {
  absl::StatusOr<dcfs::DecodedRequest> decoded = dcfs::DecodeRingRequest(
      std::bit_cast<std::array<char, sizeof(fuse_in_header)>>(slot.header()),
      slot.op_header(), slot.payload());
  if (!decoded.ok()) co_return decoded.status();
  co_return co_await Answer(*decoded, slot.reply_payload());
}

[[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> FileSystemServer::Answer(
    const dcfs::DecodedRequest &request, std::span<char> reply) {
  return HandlerOf(file_system_, request.body)
      .Run(file_system_, holds_, request, reply);
}

}  // namespace fusewire
