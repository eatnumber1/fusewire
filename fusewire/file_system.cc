// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/file_system.h"

#include <linux/fuse.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

#include "absl/functional/overload.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/status.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"

// Each coroutine here is awaited where it is called,
// by a caller that has what the references name.
// NOLINTBEGIN(cppcoreguidelines-avoid-reference-coroutine-parameters)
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
absl::StatusOr<size_t> Encode(const dcfs::EntryReply &entry, const auto &,
                              std::span<char> out) {
  return Put(dcfs::EncodeEntry(entry), out);
}
absl::StatusOr<size_t> Encode(const AttrReply &reply, const auto &,
                              std::span<char> out) {
  return Put(dcfs::EncodeAttr(reply.attr, reply.timeout), out);
}
absl::StatusOr<size_t> Encode(const dcfs::OpenReply &open, const auto &,
                              std::span<char> out) {
  return Put(dcfs::EncodeOpen(open), out);
}
absl::StatusOr<size_t> Encode(const CreateReply &reply, const auto &,
                              std::span<char> out) {
  return Put(dcfs::EncodeCreate(reply.entry, reply.open), out);
}
absl::StatusOr<size_t> Encode(const struct statvfs &stats, const auto &,
                              std::span<char> out) {
  return Put(dcfs::EncodeStatfs(stats), out);
}
absl::StatusOr<size_t> Encode(uint32_t written, const dcfs::WriteRequest &,
                              std::span<char> out) {
  return Put(dcfs::EncodeWritten(written), out);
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

// Where the reply to a read of `size` bytes goes. The kernel never asks for
// more than fits.
absl::StatusOr<std::span<char>> Room(uint32_t size, std::span<char> out) {
  if (size > out.size()) {
    return bedrock::ErrnoToStatus(EIO, "a read larger than its slot");
  }
  return out.first(size);
}

bool Add(const DirEntry &entry, dcfs::DirentWriter &writer) {
  return writer.Add(entry.name, entry.ino, entry.mode, entry.next_offset);
}
bool Add(const DirEntryPlus &entry, dcfs::DirentWriter &writer) {
  return writer.AddPlus(entry.name, entry.entry, entry.next_offset);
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
      FileSystem &file_system, const dcfs::DecodedRequest &decoded,
      std::span<char> out) const = 0;

 protected:
  constexpr Handler() = default;
};

// The Handler of kMethod, whose type says which request it takes and how its
// result becomes the reply.
template <auto kMethod>
class With;

template <typename Request, typename Result,
          co::Co<absl::StatusOr<Result>> (FileSystem::*kMethod)(
              const Header &, const Request &)>
class With<kMethod> final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &file_system,
                                     const dcfs::DecodedRequest &decoded,
                                     std::span<char> out) const override {
    const auto &request = std::get<Request>(decoded.body);
    absl::StatusOr<Result> result =
        co_await (file_system.*kMethod)(decoded.header, request);
    if (!result.ok()) co_return Failure(result.status());
    co_return Encode(*result, request, out);
  }
};

template <typename Request, co::Co<absl::Status> (FileSystem::*kMethod)(
                                const Header &, const Request &)>
class With<kMethod> final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &file_system,
                                     const dcfs::DecodedRequest &decoded,
                                     std::span<char>) const override {
    absl::Status status = co_await (file_system.*kMethod)(
        decoded.header, std::get<Request>(decoded.body));
    if (!status.ok()) co_return Failure(status);
    co_return size_t{0};
  }
};

template <>
class With<&FileSystem::Read> final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &file_system,
                                     const dcfs::DecodedRequest &decoded,
                                     std::span<char> out) const override {
    const auto &request = std::get<dcfs::ReadRequest>(decoded.body);
    absl::StatusOr<std::span<char>> room = Room(request.size, out);
    if (!room.ok()) co_return room.status();
    absl::StatusOr<size_t> size =
        co_await file_system.Read(decoded.header, request, *room);
    if (!size.ok()) co_return Failure(size.status());
    if (*size > room->size()) {
      co_return bedrock::ErrnoToStatus(EIO, "a read of more than was asked");
    }
    co_return *size;
  }
};

template <typename Request, typename Entry,
          co::Generator<Entry> (FileSystem::*kMethod)(const Header &,
                                                      const Request &)>
class With<kMethod> final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &file_system,
                                     const dcfs::DecodedRequest &decoded,
                                     std::span<char> out) const override {
    const auto &request = std::get<Request>(decoded.body);
    absl::StatusOr<std::span<char>> room = Room(request.size, out);
    if (!room.ok()) co_return room.status();
    dcfs::DirentWriter writer(*room);
    co::Generator<Entry> entries =
        (file_system.*kMethod)(decoded.header, request);
    while (const Entry *entry = co_await entries.Next()) {
      if (Add(*entry, writer)) continue;
      // An empty reply would say that the directory has ended.
      if (writer.size() == 0) {
        co_return bedrock::ErrnoToStatus(EINVAL, "no room for one entry");
      }
      co_return writer.size();
    }
    if (writer.size() == 0 && !entries.status().ok()) {
      co_return Failure(entries.status());
    }
    co_return writer.size();
  }
};

template <auto kMethod>
constexpr With<kMethod> kWith;

// For what the decoder knows and no file system serves, such as locks. The
// kernel asks no more for it.
class Unsupported final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &, const dcfs::DecodedRequest &,
                                     std::span<char>) const override {
    co_return bedrock::ErrnoToStatus(ENOSYS, "an operation that is not served");
  }
};
constexpr Unsupported kUnsupported;

// For what the kernel sends only through /dev/fuse.
class NotOfARing final : public Handler {
 public:
  co::Co<absl::StatusOr<size_t>> Run(FileSystem &, const dcfs::DecodedRequest &,
                                     std::span<char>) const override {
    co_return bedrock::ErrnoToStatus(EIO, "a request that no ring gets");
  }
};

constexpr NotOfARing kNotOfARing;

const Handler &HandlerOf(const dcfs::RequestBody &body) {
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
                     [](const dcfs::SetattrRequest &) -> const Handler & {
                       return kWith<&FileSystem::Setattr>;
                     },
                     [](const dcfs::ReadlinkRequest &) -> const Handler & {
                       return kWith<&FileSystem::Readlink>;
                     },
                     [](const dcfs::AccessRequest &) -> const Handler & {
                       return kWith<&FileSystem::Access>;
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
                       return kNotOfARing;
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
  co_return co_await HandlerOf(decoded->body)
      .Run(file_system_, *decoded, slot.reply_payload());
}

}  // namespace fusewire

// NOLINTEND(cppcoreguidelines-avoid-reference-coroutine-parameters)
