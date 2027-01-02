// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A regular file of the server's own mount that no program sees.
#ifndef FUSEWIRE_OWN_FILE_H_
#define FUSEWIRE_OWN_FILE_H_

#include <linux/fuse.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/thread.h"
#include "fusewire/ring_slot.h"
#include "ringwork/co.h"

namespace fusewire {

class OwnFileTestPeer;

// A regular file of the server's own mount that no program sees. The kernel
// keeps it because an inotify watch holds it, and the server names it to
// FUSE_NOTIFY_RETRIEVE (TakeWaitingRequest). A process of the server's looks
// it up in the mount's root by a name of 128 random bits, which nobody else
// has, and watches it. A name and not the process's pid: what the kernel keeps
// under a name is found without a request, and another pid namespace has other
// pids.
class OwnFile {
 public:
  // The node number. No file system may use it (RequestServer).
  static constexpr uint64_t kNode = ~uint64_t{0};
  // The line in the log once the file is there.
  static constexpr std::string_view kMade = "The own file is made";
  // What LogWithout begins with.
  static constexpr std::string_view kWithout = "no own file";
  // Says what a `failure` to make the file means. Says nothing of OK.
  static void LogWithout(const absl::Status &failure);

  OwnFile() = default;
  OwnFile(const OwnFile &) = delete;
  OwnFile &operator=(const OwnFile &) = delete;
  OwnFile(OwnFile &&) = delete;
  OwnFile &operator=(OwnFile &&) = delete;
  // Waits for the thread of Start, which ends with the connection at the
  // latest.
  ~OwnFile() = default;

  // Makes the file, once, on a thread of its own, under `copy`: a detached
  // copy of the mount, which the thread closes when that is done, since it
  // keeps the file system alive. Then calls `made`, on that thread, if the
  // file is there, and logs why not otherwise. Does not wait: the file takes
  // requests that are served, and those may wait for what the caller does.
  absl::Status Start(bedrock::FileDescriptor copy,
                     absl::AnyInvocable<void() &&> made);
  // What that thread does under `directory`, the mount's root. Waits for the
  // server's answers. Once.
  absl::Status Make(const std::string &directory);
  // Whether the kernel has the file. On any thread.
  bool known() const;
  // Whether `request`, with its `payload`, is about this file: it names kNode,
  // or it looks the file's name up in the root (FUSE_ROOT_ID), from whatever
  // process. On any thread. Each request comes here, so most cost one or two
  // comparisons.
  bool IsOurs(const fuse_in_header &request,
              std::span<const char> payload) const {
    if (request.nodeid == kNode) return true;
    if (request.opcode != FUSE_LOOKUP || request.nodeid != FUSE_ROOT_ID) {
      return false;
    }
    return payload.size() >= kNameSize && named_.load() &&
           std::ranges::equal(payload.first<kNameSize>(), name_);
  }
  // Answers such a request, as RequestServer::Serve does: writes the reply's
  // payload and returns its size. On any thread.
  co::Co<absl::StatusOr<size_t>> Answer(SlotRequest &slot);

 private:
  friend class OwnFileTestPeer;

  // Makes name_.
  absl::Status Name();
  // What the thread of Start does.
  void MakeThrough(bedrock::FileDescriptor copy,
                   absl::AnyInvocable<void() &&> made);

  // In hex, with its NUL, as a lookup has it. Written before named_ is set. Of
  // a constant size, so that the compare for each request has a bound that the
  // compiler sees.
  static constexpr size_t kNameSize = (size_t{4} * sizeof(uint64_t)) + 1;
  std::array<char, kNameSize> name_ = {};
  std::atomic<bool> named_ = false;
  // Whether a lookup of the name has been answered.
  std::atomic<bool> answered_ = false;
  std::atomic<bool> known_ = false;
  // Stays open as long as the object lives, so that the watch holds the file.
  bedrock::FileDescriptor watch_;
  // Last: it uses the members above.
  std::optional<absl::StatusOr<bedrock::Thread>> thread_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_OWN_FILE_H_
