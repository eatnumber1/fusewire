// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/kernel_holds.h"

#include <linux/fuse.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/sharded.h"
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
  auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  HeldNode &held = shard.value[id];
  // The one before goes with the argument, after the lock.
  held.node.swap(node);
  ++held.lookups;
  held.type = type;
}

void KernelHolds::Forget(std::span<const dcfs::ForgetOne> forgets) {
  for (const dcfs::ForgetOne &forget : forgets) {
    // Destroyed after the lock: what a file system does there is its own
    // affair.
    absl_nullable std::shared_ptr<Node> gone;
    auto &shard = nodes_.Of(forget.nodeid);
    absl::MutexLock lock(shard.mutex);
    auto held = shard.value.find(forget.nodeid);
    if (held == shard.value.end()) continue;
    if (forget.nlookup < held->second.lookups) {
      held->second.lookups -= forget.nlookup;
      continue;
    }
    gone = std::move(held->second.node);
    shard.value.erase(held);
  }
}

absl_nullable std::shared_ptr<Node> KernelHolds::FindNode(uint64_t id) const {
  if (id == FUSE_ROOT_ID) return root_;
  const auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  auto held = shard.value.find(id);
  return held == shard.value.end() ? nullptr : held->second.node;
}

mode_t KernelHolds::TypeOf(uint64_t id) const {
  if (id == FUSE_ROOT_ID) return S_IFDIR;
  const auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  auto held = shard.value.find(id);
  return held == shard.value.end() ? 0 : held->second.type;
}

uint64_t KernelHolds::AddOpenFile(absl_nonnull std::unique_ptr<OpenFile> file) {
  constexpr size_t kParts = decltype(open_files_)::kShards;
  // The -1 of a failure would give a part too.
  auto part = static_cast<unsigned>(sched_getcpu()) % kParts;
  auto &shard = open_files_.At(part);
  absl::MutexLock lock(shard.mutex);
  uint64_t handle = (++shard.value.last * kParts) + part;
  shard.value.files.emplace(handle, std::move(file));
  return handle;
}

OpenFile *absl_nullable KernelHolds::FindOpenFile(uint64_t handle) const {
  const auto &shard = open_files_.At(handle);
  absl::MutexLock lock(shard.mutex);
  auto open = shard.value.files.find(handle);
  return open == shard.value.files.end() ? nullptr : open->second.get();
}

absl_nullable std::unique_ptr<OpenFile> KernelHolds::TakeOpenFile(
    uint64_t handle) {
  auto &shard = open_files_.At(handle);
  absl::MutexLock lock(shard.mutex);
  auto open = shard.value.files.extract(handle);
  return open.empty() ? nullptr : std::move(open.mapped());
}

}  // namespace fusewire
