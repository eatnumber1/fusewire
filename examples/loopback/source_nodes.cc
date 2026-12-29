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

#include "absl/base/call_once.h"
#include "absl/base/nullability.h"
#include "absl/log/log.h"
#include "absl/memory/memory.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "bedrock/blocking.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "examples/loopback/closer.h"
#include "examples/loopback/source_handles.h"
#include "fusewire/node_ref.h"

namespace loopback {
namespace {

namespace syscalls = ::bedrock::syscalls;
using ::bedrock::FileDescriptor;

// The node id by which the kernel knows the root (FUSE_ROOT_ID).
constexpr uint64_t kRoot = 1;

}  // namespace

SourceNode::~SourceNode() {
  // First: the last descriptor of an object is closer_'s to close.
  backing_.reset();
  nodes_.Drop(identity_, std::move(fd_));
}

std::optional<int32_t> SourceNode::BackingId() {
  const FileDescriptor *device = nodes_.passthrough_;
  if (device == nullptr) return std::nullopt;
  bedrock::BlockOnPurpose(
      "it waits at most for another thread that makes the same quick call",
      [&] { absl::call_once(backed_, [&] { Back(*device); }); });
  if (!backing_.has_value()) return std::nullopt;
  return backing_->id();
}

void SourceNode::Back(const FileDescriptor &device) {
  absl::StatusOr<fusewire::BackingFile> backing =
      fusewire::BackingFile::Of(device, fd_);
  if (backing.ok()) {
    backing_.emplace(*std::move(backing));
  } else {
    LOG_FIRST_N(INFO, 1) << "Not every file is read and written by the kernel: "
                         << backing.status();
  }
}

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
      root_(*this, std::move(root), identity, kRoot, /*generation=*/0) {}

absl_nullable NodeRef SourceNodes::Find(const Identity &identity) {
  if (identity == root_.identity()) return fusewire::Borrowed(root_);
  absl::MutexLock lock(mutex_);
  const std::weak_ptr<SourceNode> *known = by_identity_.Find(identity);
  return known == nullptr ? nullptr : known->lock();
}

absl::StatusOr<Entry> SourceNodes::Enter(FileDescriptor fd) {
  ASSIGN_OR_RETURN(struct stat st, syscalls::fstat(fd));
  Identity identity = IdentityOf(st);
  // `fd` keeps the inode number from another object meanwhile.
  NodeRef node = Find(identity);
  if (node == nullptr) {
    uint32_t generation = 0;
    if (Lasting() && st.st_dev == device_) {
      ASSIGN_OR_RETURN(generation, SourceHandles::Generation(fd));
    }
    node = Add(std::move(fd), identity, generation);
  }
  return EntryOf(std::move(node), st);
}

absl::StatusOr<Entry> SourceNodes::EnterId(uint64_t id) {
  if (!handles_) return bedrock::ErrnoToStatus(ESTALE, "a node with no handle");
  ASSIGN_OR_RETURN(FileDescriptor fd, handles_->Open(id));
  // Of a directory the kernel asks next what is above it, and opens it only
  // if that ends at the root. A file outside the source is served to whoever
  // makes up a handle of it, as by an NFS server without subtree_check: it
  // takes CAP_DAC_READ_SEARCH, or an NFS client.
  return Enter(std::move(fd));
}

absl_nonnull NodeRef SourceNodes::Add(FileDescriptor fd,
                                      const Identity &identity,
                                      uint32_t generation) {
  absl::MutexLock lock(mutex_);
  std::weak_ptr<SourceNode> &known = by_identity_[identity];
  NodeRef node = known.lock();
  if (node != nullptr) return node;
  uint64_t id =
      Lasting() && identity.first == device_ ? identity.second : next_++;
  node = fusewire::MakeNode<SourceNode>(*this, std::move(fd), identity, id,
                                        generation);
  known = node;
  return node;
}

void SourceNodes::Drop(const Identity &identity, FileDescriptor fd) {
  {
    absl::MutexLock lock(mutex_);
    const std::weak_ptr<SourceNode> *known = by_identity_.Find(identity);
    // Another thread may have made a new node of the object since.
    if (known != nullptr && known->expired()) by_identity_.Take(identity);
  }
  closer_.Close(std::move(fd));
}

Entry EntryOf(absl_nonnull NodeRef node, const struct stat &st) {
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
