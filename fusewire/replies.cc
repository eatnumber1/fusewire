// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/replies.h"

#include <linux/limits.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/types/optional_ref.h"
#include "bedrock/status.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"

namespace fusewire {
absl::StatusOr<size_t> PutBytes(std::span<const char> reply,
                                std::span<char> out) {
  if (reply.size() > out.size()) {
    return bedrock::ErrnoToStatus(EIO, "a reply larger than its slot");
  }
  std::ranges::copy(reply, out.begin());
  return reply.size();
}

absl::StatusOr<size_t> CheckSize(size_t size, size_t most) {
  if (size > most) {
    return bedrock::ErrnoToStatus(EIO, "a reply larger than its room");
  }
  return size;
}

absl::StatusOr<size_t> PutReply(const AttrReply &reply,
                                const dcfs::GetattrRequest &,
                                std::span<char> out) {
  return PutBytes(dcfs::EncodeAttr(reply.attr, reply.timeout), out);
}
absl::StatusOr<size_t> PutReply(const StatxReply &reply,
                                const dcfs::StatxRequest &,
                                std::span<char> out) {
  return PutBytes(
      dcfs::EncodeStatx(reply.attr, reply.birth_time, reply.timeout), out);
}
absl::StatusOr<size_t> PutReply(const AttrReply &reply,
                                const dcfs::SetattrRequest &,
                                std::span<char> out) {
  return PutBytes(dcfs::EncodeAttr(reply.attr, reply.timeout), out);
}
absl::StatusOr<size_t> PutReply(const struct statvfs &stats,
                                const dcfs::StatfsRequest &,
                                std::span<char> out) {
  return PutBytes(dcfs::EncodeStatfs(stats), out);
}
absl::StatusOr<size_t> PutReply(uint32_t written, const dcfs::WriteRequest &,
                                std::span<char> out) {
  return PutBytes(dcfs::EncodeWritten(written), out);
}
absl::StatusOr<size_t> PutReply(uint32_t events, const dcfs::PollRequest &,
                                std::span<char> out) {
  return PutBytes(dcfs::EncodePoll(events), out);
}
absl::StatusOr<size_t> PutReply(absl::optional_ref<const dcfs::FileLock> lock,
                                const dcfs::GetlkRequest &,
                                std::span<char> out) {
  return PutBytes(dcfs::EncodeLock(lock), out);
}
absl::StatusOr<size_t> PutReply(uint64_t copied,
                                const dcfs::CopyFileRangeRequest &request,
                                std::span<char> out) {
  return PutBytes(dcfs::EncodeCopied(request.width, copied), out);
}
absl::StatusOr<size_t> PutReply(int64_t offset, const dcfs::LseekRequest &,
                                std::span<char> out) {
  return PutBytes(dcfs::EncodeLseek(offset), out);
}
absl::StatusOr<size_t> PutReply(const IoctlReply &reply,
                                const dcfs::FuseIoctlRequest &request,
                                std::span<char> out) {
  if (reply.out.size() > request.out_size) {
    return bedrock::ErrnoToStatus(EIO, "an ioctl's reply larger than asked");
  }
  return PutBytes(dcfs::EncodeIoctl(reply.result, reply.out), out);
}
struct statvfs NoStatistics() {
  // As libfuse (lib/fuse_lowlevel.c:do_statfs, libfuse 3.18.3).
  constexpr uint64_t kBlock = 512;
  struct statvfs stats = {};
  stats.f_bsize = kBlock;
  stats.f_namemax = NAME_MAX;
  return stats;
}

absl::Status Failure(const absl::Status &failed) {
  int errnum = bedrock::StatusToErrno(failed);
  std::optional<dcfs::ReplyError> error = dcfs::ReplyError::IfError(errnum);
  int answer = error.has_value() ? error->errnum() : EIO;
  if (answer == errnum) return failed;
  return bedrock::ErrnoToStatus(answer, "a file system's answer");
}

bool HasInvalidAttributes(const struct stat &attr) {
  switch (attr.st_mode & S_IFMT) {
    case S_IFREG:
    case S_IFDIR:
    case S_IFLNK:
    case S_IFCHR:
    case S_IFBLK:
    case S_IFIFO:
    case S_IFSOCK:
      return attr.st_size < 0;
    default:
      return true;
  }
}

absl::Status CheckName(std::string_view name) {
  if (name.empty() || name.size() > dcfs::kLongestName ||
      absl::StrContains(name, '/')) {
    return bedrock::ErrnoToStatus(EIO, "an entry with an invalid name");
  }
  return absl::OkStatus();
}

}  // namespace fusewire
