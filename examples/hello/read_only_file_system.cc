// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/hello/read_only_file_system.h"

#include <linux/limits.h>
#include <sys/statvfs.h>

#include <cstddef>
#include <optional>

#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/kernel_holds.h"
#include "ringwork/co.h"

namespace hello {

co::Co<absl::StatusOr<fusewire::StatxReply>> ReadOnlyFileSystem::Statx(
    const Header &header, fusewire::Node &node,
    fusewire::OpenFile *absl_nullable file, const dcfs::StatxRequest &request) {
  absl::StatusOr<fusewire::AttrReply> reply =
      co_await Getattr(header, node, file, {.fh = request.fh});
  if (!reply.ok()) co_return reply.status();
  co_return fusewire::StatxReply{.attr = reply->attr,
                                 .birth_time = std::nullopt,
                                 .timeout = reply->timeout};
}

co::Co<absl::StatusOr<struct statvfs>> ReadOnlyFileSystem::Statfs(
    const Header & /*header*/, fusewire::Node & /*node*/,
    const dcfs::StatfsRequest & /*request*/) {
  // The size of the kernel's own small file systems.
  constexpr size_t kBlockSize = 4096;
  struct statvfs stats = {};
  stats.f_bsize = kBlockSize;
  stats.f_frsize = kBlockSize;
  stats.f_namemax = NAME_MAX;
  co_return stats;
}

}  // namespace hello
