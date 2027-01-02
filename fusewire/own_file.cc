// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/own_file.h"

// S_IFREG: include-cleaner attributes it to this header, not <sys/stat.h>,
// once <fcntl.h> is in the translation unit (bedrock/syscalls.h includes it).
#include <fcntl.h>
#include <linux/fuse.h>
#include <sys/inotify.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/strip.h"
#include "absl/time/time.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/thread.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"

namespace fusewire {
namespace {

// chosen: readable, as a file that no program writes.
constexpr mode_t kPermissions = 0444;

fuse_attr Attributes() {
  fuse_attr attr = {};
  attr.ino = OwnFile::kNode;
  attr.mode = S_IFREG | kPermissions;
  attr.nlink = 1;
  attr.size = 0;
  return attr;
}

// The answer to the lookup. The kernel keeps no name.
fuse_entry_out EntryOut() {
  dcfs::WireTimeout valid = dcfs::ToWireTimeout(absl::InfiniteDuration());
  fuse_entry_out entry = {};
  entry.nodeid = OwnFile::kNode;
  entry.generation = 0;
  entry.entry_valid = 0;
  entry.entry_valid_nsec = 0;
  entry.attr_valid = valid.seconds;
  entry.attr_valid_nsec = valid.nanoseconds;
  entry.attr = Attributes();
  return entry;
}

fuse_attr_out AttrOut() {
  dcfs::WireTimeout valid = dcfs::ToWireTimeout(absl::InfiniteDuration());
  fuse_attr_out attr = {};
  attr.attr_valid = valid.seconds;
  attr.attr_valid_nsec = valid.nanoseconds;
  attr.attr = Attributes();
  return attr;
}

}  // namespace

absl::Status OwnFile::Start(bedrock::FileDescriptor copy,
                            absl::AnyInvocable<void() &&> made) {
  return thread_
      .emplace(bedrock::Thread::Start(
          {.name = "fuse-own-file"},
          [this, held = std::move(copy), tell = std::move(made)]() mutable {
            MakeThrough(std::move(held), std::move(tell));
          }))
      .status();
}

void OwnFile::MakeThrough(bedrock::FileDescriptor copy,
                          absl::AnyInvocable<void() &&> made) {
  // By our pid: the process of Make has none of our descriptors.
  std::string descriptor = bedrock::ProcFdPath(copy);
  absl::Status there =
      Make(absl::StrCat("/proc/", bedrock::syscalls::getpid(),
                        absl::StripPrefix(descriptor, "/proc/self")));
  copy = bedrock::FileDescriptor();
  if (!there.ok()) {
    LogWithout(there);
    return;
  }
  std::move(made)();
  LOG(INFO) << kMade;
}

void OwnFile::LogWithout(const absl::Status &failure) {
  bedrock::LogIfFailed(failure,
                       "no own file: waiting requests are asked for by "
                       "ustat(2), and where that is refused too, a request can "
                       "wait until another one of its CPU is answered");
}

absl::Status OwnFile::Name() {
  std::array<uint8_t, 2 * sizeof(uint64_t)> bytes = {};
  RETURN_IF_ERROR(bedrock::syscalls::getrandom(bytes));
  auto halves = std::bit_cast<std::array<uint64_t, 2>>(bytes);
  std::string hex = absl::StrCat(absl::Hex(halves[0], absl::kZeroPad16),
                                 absl::Hex(halves[1], absl::kZeroPad16));
  std::ranges::copy(hex, name_.begin());
  named_ = true;
  return absl::OkStatus();
}

absl::Status OwnFile::Make(const std::string &directory) {
  if (!named_.load()) RETURN_IF_ERROR(Name());
  ASSIGN_OR_RETURN(watch_, bedrock::syscalls::inotify_init1(0));
  std::string path = absl::StrCat(
      directory, "/", std::string_view(name_.data(), name_.size() - 1));
  std::atomic<pid_t> process = 0;
  RETURN_IF_ERROR(bedrock::syscalls::inotify_add_watch_in_own_process(
                      watch_, path, IN_DELETE_SELF, process)
                      .status());
  if (!answered_.load()) {
    watch_ = bedrock::FileDescriptor();
    return bedrock::ErrnoToStatus(EEXIST, "the watched file is not ours");
  }
  known_ = true;
  return absl::OkStatus();
}

bool OwnFile::known() const { return known_.load(); }

co::Co<absl::StatusOr<size_t>> OwnFile::Answer(SlotRequest &slot) {
  switch (slot.header().opcode) {
    case FUSE_LOOKUP:
      answered_ = true;
      bedrock::Store(slot.reply_payload(), EntryOut());
      co_return sizeof(fuse_entry_out);
    case FUSE_GETATTR:
      bedrock::Store(slot.reply_payload(), AttrOut());
      co_return sizeof(fuse_attr_out);
    case FUSE_ACCESS:
      co_return size_t{0};
    default:
      // Not ENOSYS, which the kernel takes as "this server never does that":
      // it then turns the operation off for the whole mount, as fc->no_open
      // does for FUSE_OPEN (fs/fuse/file.c, Linux v6.18).
      co_return bedrock::ErrnoToStatus(EIO, "OwnFile");
  }
}

}  // namespace fusewire
