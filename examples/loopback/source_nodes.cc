// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/loopback/source_nodes.h"

#include <asm-generic/errno.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/memory/memory.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "examples/loopback/closer.h"
#include "examples/loopback/source_handles.h"
#include "fusewire/file_system.h"

namespace loopback {
namespace {

namespace syscalls = ::bedrock::syscalls;
using ::bedrock::FileDescriptor;

// The node id by which the kernel knows the root (FUSE_ROOT_ID).
constexpr uint64_t kRoot = 1;

}  // namespace

SourceNode::~SourceNode() { nodes_.Drop(identity_, std::move(fd_)); }

absl::StatusOr<absl_nonnull std::unique_ptr<SourceNodes>> SourceNodes::Of(
    FileDescriptor root, std::optional<SourceHandles> handles, Closer &closer) {
  ASSIGN_OR_RETURN(struct stat st, syscalls::fstat(root));
  ASSIGN_OR_RETURN(struct timespec now,
                   // NOLINTNEXTLINE(misc-include-cleaner): <ctime> has it
                   syscalls::clock_gettime(CLOCK_REALTIME));
  auto first = static_cast<uint64_t>(
      absl::ToInt64Nanoseconds(absl::DurationFromTimespec(now)));
  return absl::WrapUnique(new SourceNodes(std::move(root), IdentityOf(st),
                                          std::move(handles), closer, first));
}

SourceNodes::SourceNodes(FileDescriptor root, const Identity &identity,
                         std::optional<SourceHandles> handles, Closer &closer,
                         uint64_t first)
    : device_(identity.first),
      handles_(std::move(handles)),
      closer_(closer),
      next_(first),
      // The kernel names the root without a lookup and never forgets it.
      root_(std::make_shared<SourceNode>(*this, std::move(root), identity,
                                         kRoot, /*generation=*/0)) {
  by_identity_[identity] = root_;
}

absl_nullable std::shared_ptr<SourceNode> SourceNodes::Find(
    const Identity &identity) {
  absl::MutexLock lock(mutex_);
  auto known = by_identity_.find(identity);
  return known == by_identity_.end() ? nullptr : known->second.lock();
}

absl::StatusOr<fusewire::Entry> SourceNodes::Enter(FileDescriptor fd) {
  ASSIGN_OR_RETURN(struct stat st, syscalls::fstat(fd));
  Identity identity = IdentityOf(st);
  // `fd` keeps the inode number from another object meanwhile.
  std::shared_ptr<SourceNode> node = Find(identity);
  if (node == nullptr) {
    uint32_t generation = 0;
    if (Lasting() && st.st_dev == device_) {
      ASSIGN_OR_RETURN(generation, SourceHandles::Generation(fd));
    }
    node = Add(std::move(fd), identity, generation);
  }
  return EntryOf(std::move(node), st);
}

absl::StatusOr<fusewire::Entry> SourceNodes::EnterId(uint64_t id) {
  if (!handles_) return bedrock::ErrnoToStatus(ESTALE, "a node with no handle");
  ASSIGN_OR_RETURN(FileDescriptor fd, handles_->Open(id));
  // Of a directory the kernel asks next what is above it, and opens it only
  // if that ends at the root. A file outside the source is served to whoever
  // makes up a handle of it, as by an NFS server without subtree_check: it
  // takes CAP_DAC_READ_SEARCH, or an NFS client.
  return Enter(std::move(fd));
}

absl_nonnull std::shared_ptr<SourceNode> SourceNodes::Add(
    FileDescriptor fd, const Identity &identity, uint32_t generation) {
  absl::MutexLock lock(mutex_);
  std::weak_ptr<SourceNode> &known = by_identity_[identity];
  std::shared_ptr<SourceNode> node = known.lock();
  if (node != nullptr) return node;
  uint64_t id =
      Lasting() && identity.first == device_ ? identity.second : next_++;
  node = std::make_shared<SourceNode>(*this, std::move(fd), identity, id,
                                      generation);
  known = node;
  return node;
}

void SourceNodes::Drop(const Identity &identity, FileDescriptor fd) {
  {
    absl::MutexLock lock(mutex_);
    auto known = by_identity_.find(identity);
    // Another thread may have made a new node of the object since.
    if (known != by_identity_.end() && known->second.expired()) {
      by_identity_.erase(known);
    }
  }
  closer_.Close(std::move(fd));
}

fusewire::Entry EntryOf(absl_nonnull std::shared_ptr<SourceNode> node,
                        const struct stat &st) {
  uint64_t id = node->id();
  uint64_t generation = node->generation();
  // No timeouts: the source can change without the kernel hearing of it.
  return {.id = id,
          .node = std::move(node),
          .generation = generation,
          .attr = st,
          .entry_timeout = {},
          .attr_timeout = {}};
}

}  // namespace loopback
