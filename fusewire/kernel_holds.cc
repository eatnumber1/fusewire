// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/kernel_holds.h"

#include <linux/fuse.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/synchronization/mutex.h"
#include "fusewire/fuse_wire.h"

namespace fusewire {

Node::~Node() = default;
OpenFile::~OpenFile() = default;

KernelHolds::KernelHolds(absl_nonnull std::shared_ptr<Node> root)
    : root_(std::move(root)) {}
KernelHolds::~KernelHolds() = default;

void KernelHolds::AddLookup(uint64_t id, mode_t type,
                            absl_nonnull std::shared_ptr<Node> node) {
  if (id == FUSE_ROOT_ID) return;
  absl::MutexLock lock(mutex_);
  HeldNode &held = nodes_[id];
  // The one before goes with the argument, after the lock.
  held.node.swap(node);
  ++held.lookups;
  held.type = type;
}

void KernelHolds::Forget(std::span<const dcfs::ForgetOne> forgets) {
  // Destroyed after the lock: what a file system does there is its own affair.
  std::vector<std::shared_ptr<Node>> gone;
  absl::MutexLock lock(mutex_);
  for (const dcfs::ForgetOne &forget : forgets) {
    auto held = nodes_.find(forget.nodeid);
    if (held == nodes_.end()) continue;
    if (forget.nlookup < held->second.lookups) {
      held->second.lookups -= forget.nlookup;
      continue;
    }
    gone.push_back(std::move(held->second.node));
    nodes_.erase(held);
  }
}

absl_nullable std::shared_ptr<Node> KernelHolds::FindNode(uint64_t id) const {
  if (id == FUSE_ROOT_ID) return root_;
  absl::MutexLock lock(mutex_);
  auto held = nodes_.find(id);
  return held == nodes_.end() ? nullptr : held->second.node;
}

mode_t KernelHolds::TypeOf(uint64_t id) const {
  if (id == FUSE_ROOT_ID) return S_IFDIR;
  absl::MutexLock lock(mutex_);
  auto held = nodes_.find(id);
  return held == nodes_.end() ? 0 : held->second.type;
}

uint64_t KernelHolds::AddOpenFile(absl_nonnull std::unique_ptr<OpenFile> file) {
  absl::MutexLock lock(mutex_);
  open_files_.emplace(++last_handle_, std::move(file));
  return last_handle_;
}

OpenFile *absl_nullable KernelHolds::FindOpenFile(uint64_t handle) const {
  absl::MutexLock lock(mutex_);
  auto open = open_files_.find(handle);
  return open == open_files_.end() ? nullptr : open->second.get();
}

absl_nullable std::unique_ptr<OpenFile> KernelHolds::TakeOpenFile(
    uint64_t handle) {
  absl::MutexLock lock(mutex_);
  auto open = open_files_.extract(handle);
  return open.empty() ? nullptr : std::move(open.mapped());
}

}  // namespace fusewire
