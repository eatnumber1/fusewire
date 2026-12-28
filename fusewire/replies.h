// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The replies to requests that need nothing of what the kernel holds, for
// FileSystemServer.
#ifndef FUSEWIRE_REPLIES_H_
#define FUSEWIRE_REPLIES_H_

#include <sys/stat.h>
#include <sys/statvfs.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/types/optional_ref.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"

namespace fusewire {

// Each of the first ones puts a reply into the slot, over the request, and
// gives its size.
absl::StatusOr<size_t> PutBytes(std::span<const char> reply,
                                std::span<char> out);

// The reply of each type of result.
absl::StatusOr<size_t> PutReply(const AttrReply &reply,
                                const dcfs::GetattrRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(const StatxReply &reply,
                                const dcfs::StatxRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(const AttrReply &reply,
                                const dcfs::SetattrRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(const struct statvfs &stats,
                                const dcfs::StatfsRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(uint32_t written,
                                const dcfs::WriteRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(uint32_t events,
                                const dcfs::PollRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(absl::optional_ref<const dcfs::FileLock> lock,
                                const dcfs::GetlkRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(uint64_t copied,
                                const dcfs::CopyFileRangeRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(int64_t offset,
                                const dcfs::LseekRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(const IoctlReply &reply,
                                const dcfs::FuseIoctlRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(const std::string &target,
                                const dcfs::ReadlinkRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(const std::string &value,
                                const dcfs::GetxattrRequest &request,
                                std::span<char> out);
absl::StatusOr<size_t> PutReply(const std::string &list,
                                const dcfs::ListxattrRequest &request,
                                std::span<char> out);

// What a file system without statistics has, as libfuse says it
// (lib/fuse_lowlevel.c:do_statfs, libfuse 3.18.3).
struct statvfs NoStatistics();

// The answer to a program whose request `failed`.
absl::Status Failure(const absl::Status &failed);

// Whether the kernel refuses an entry with these attributes
// (fs/fuse/dir.c:fuse_invalid_attr, Linux v6.18).
bool HasInvalidAttributes(const struct stat &attr);

// Refuses the name of an entry of a READDIRPLUS that the kernel refuses. It
// then neither links nor forgets that entry and those that follow
// (fs/fuse/readdir.c:parse_dirplusfile, Linux v6.18).
absl::Status CheckName(std::string_view name);

}  // namespace fusewire

#endif  // FUSEWIRE_REPLIES_H_
