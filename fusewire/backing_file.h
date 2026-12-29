// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_BACKING_FILE_H_
#define FUSEWIRE_BACKING_FILE_H_

#include <cstdint>
#include <utility>

#include "absl/status/statusor.h"
#include "bedrock/fd.h"

namespace fusewire {

// A file that the kernel knows, so that it can itself read and write it for
// the programs that have a file of the mount open (passthrough). An open whose
// reply names `id()` as its Opened::backing_id sends the server no READ and no
// WRITE, and reads of a mapping come to it no more either.
//
// All opens of a node that last at the same time must name the same one, or
// none (fs/fuse/iomode.c:fuse_file_io_open, Linux v6.18): another open fails
// with EIO. So a file system best makes one for a node when it is first opened,
// and keeps it, or that there is none, for as long as the node.
class BackingFile {
 public:
  // Tells the kernel of the regular file that `file` is open on, which may be
  // an O_PATH descriptor: each open of a program opens it again, as it opens
  // the mount's, but with the rights of this process. `file` may then be
  // closed. `device` is the FUSE device, and outlives this.
  //
  // EPERM without CAP_SYS_ADMIN, or if the reply to FUSE_INIT has not granted
  // dcfs::InitFlag::kPassthrough. ELOOP if the file system of `file` is stacked
  // on others, and InitLimits::max_stack_depth says no more than that.
  static absl::StatusOr<BackingFile> Of(const bedrock::FileDescriptor &device,
                                        const bedrock::FileDescriptor &file);
  BackingFile(const BackingFile &) = delete;
  BackingFile &operator=(const BackingFile &) = delete;
  BackingFile(BackingFile &&other) noexcept
      : device_(other.device_), id_(std::exchange(other.id_, 0)) {}
  BackingFile &operator=(BackingFile &&) = delete;
  // No later open can name it. Those that have, go on.
  ~BackingFile();

  int32_t id() const { return id_; }

 private:
  BackingFile(const bedrock::FileDescriptor &device, int32_t id)
      : device_(device), id_(id) {}

  const bedrock::FileDescriptor &device_;
  // 0 once it is moved from: the kernel gives none.
  int32_t id_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_BACKING_FILE_H_
