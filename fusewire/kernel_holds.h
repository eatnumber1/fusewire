// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The nodes and the open files that the kernel holds: each is kept until the
// kernel lets go of it.
#ifndef FUSEWIRE_KERNEL_HOLDS_H_
#define FUSEWIRE_KERNEL_HOLDS_H_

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
#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/sharded.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/node_ref.h"

namespace fusewire {

// What the kernel holds of one connection. Any thread may call each method, and
// those that use different nodes or files seldom wait for each other. `Node`
// and `OpenFile` are the file system's (fusewire::FileSystem).
template <typename Node, typename OpenFile>
class KernelHolds {
 public:
  // The kernel holds `root` from the start and never forgets it. It outlives
  // this and every NodeRef that this gives.
  explicit KernelHolds(Node &root) : root_(root) {}
  KernelHolds(const KernelHolds &) = delete;
  KernelHolds &operator=(const KernelHolds &) = delete;
  KernelHolds(KernelHolds &&) = delete;
  KernelHolds &operator=(KernelHolds &&) = delete;
  ~KernelHolds() = default;

  // Counts a lookup of the node numbered `id`, for a reply that is yet to be
  // sent: the kernel may forget it before the sender goes on. If another node
  // had the number, `node` takes its place, and the kernel's forgets of both
  // count together, because they have only the number. `type` is the file type
  // that the reply gives it, as S_IFREG.
  void AddLookup(uint64_t id, mode_t type, absl_nonnull NodeRef<Node> node);
  // Takes back lookups, and lets go of each node that has none left. They are
  // taken one after another: another thread may see one forgotten and the next
  // not yet, and may add a lookup of a node that this has just let go of.
  void Forget(std::span<const dcfs::ForgetOne> forgets);
  // The node numbered `id`, or null if the kernel holds none.
  absl_nullable NodeRef<Node> FindNode(uint64_t id) const;

  // The type that it was last given with, or 0 if the kernel holds none. The
  // root is a directory.
  mode_t TypeOf(uint64_t id) const;

  // Keeps `file`, for a reply that is yet to be sent, and gives the number that
  // the kernel is to call it by. No number comes twice.
  uint64_t AddOpenFile(absl_nonnull std::unique_ptr<OpenFile> file);
  // The open file with the number `handle`, or null. It stays until
  // TakeOpenFile, which the kernel asks for only once no request uses it.
  OpenFile *absl_nullable FindOpenFile(uint64_t handle) const;
  // Gives up the open file, or null if there is none.
  absl_nullable std::unique_ptr<OpenFile> TakeOpenFile(uint64_t handle);

 private:
  struct HeldNode {
    absl_nullable NodeRef<Node> node;
    uint64_t lookups = 0;
    mode_t type = 0;
  };
  // Those that one CPU has opened, and the last number that it gave.
  struct OpenFiles {
    absl::flat_hash_map<uint64_t, std::unique_ptr<OpenFile>> files;
    uint64_t last = 0;
  };

  Node &root_;
  // By number.
  bedrock::Sharded<absl::flat_hash_map<uint64_t, HeldNode>> nodes_;
  // By the CPU that opened them, which is mostly the one that uses them. The
  // rest of a handle divided by the number of parts says which part has it.
  bedrock::Sharded<OpenFiles> open_files_;
};

template <typename Node, typename OpenFile>
void KernelHolds<Node, OpenFile>::AddLookup(uint64_t id, mode_t type,
                                            absl_nonnull NodeRef<Node> node) {
  if (id == FUSE_ROOT_ID) return;
  auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  HeldNode &held = shard.value[id];
  // The one before goes with the argument, after the lock.
  held.node.swap(node);
  ++held.lookups;
  held.type = type;
}

template <typename Node, typename OpenFile>
void KernelHolds<Node, OpenFile>::Forget(
    std::span<const dcfs::ForgetOne> forgets) {
  for (const dcfs::ForgetOne &forget : forgets) {
    // Destroyed after the lock: what a file system does there is its own
    // affair.
    absl_nullable NodeRef<Node> gone;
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

template <typename Node, typename OpenFile>
absl_nullable NodeRef<Node> KernelHolds<Node, OpenFile>::FindNode(
    uint64_t id) const {
  if (id == FUSE_ROOT_ID) return Borrowed(root_);
  const auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  auto held = shard.value.find(id);
  return held == shard.value.end() ? nullptr : held->second.node;
}

template <typename Node, typename OpenFile>
mode_t KernelHolds<Node, OpenFile>::TypeOf(uint64_t id) const {
  if (id == FUSE_ROOT_ID) return S_IFDIR;
  const auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  auto held = shard.value.find(id);
  return held == shard.value.end() ? 0 : held->second.type;
}

template <typename Node, typename OpenFile>
uint64_t KernelHolds<Node, OpenFile>::AddOpenFile(
    absl_nonnull std::unique_ptr<OpenFile> file) {
  constexpr size_t kParts = decltype(open_files_)::kShards;
  // The -1 of a failure would give a part too.
  auto part = static_cast<unsigned>(sched_getcpu()) % kParts;
  auto &shard = open_files_.At(part);
  absl::MutexLock lock(shard.mutex);
  uint64_t handle = (++shard.value.last * kParts) + part;
  shard.value.files.emplace(handle, std::move(file));
  return handle;
}

template <typename Node, typename OpenFile>
OpenFile *absl_nullable KernelHolds<Node, OpenFile>::FindOpenFile(
    uint64_t handle) const {
  const auto &shard = open_files_.At(handle);
  absl::MutexLock lock(shard.mutex);
  auto open = shard.value.files.find(handle);
  return open == shard.value.files.end() ? nullptr : open->second.get();
}

template <typename Node, typename OpenFile>
absl_nullable std::unique_ptr<OpenFile>
KernelHolds<Node, OpenFile>::TakeOpenFile(uint64_t handle) {
  auto &shard = open_files_.At(handle);
  absl::MutexLock lock(shard.mutex);
  auto open = shard.value.files.extract(handle);
  return open.empty() ? nullptr : std::move(open.mapped());
}

}  // namespace fusewire

#endif  // FUSEWIRE_KERNEL_HOLDS_H_
