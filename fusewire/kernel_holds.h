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
#include <vector>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/sharded.h"
#include "bedrock/steady_map.h"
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
  // Takes back lookups, and gives up each node that has none left. They are
  // taken one after another: another thread may see one forgotten and the next
  // not yet, and may add a lookup of a node that this has just given up.
  std::vector<absl_nonnull NodeRef<Node>> Forget(
      std::span<const dcfs::ForgetOne> forgets);
  // The node numbered `id`, or null if the kernel holds none.
  absl_nullable NodeRef<Node> FindNode(uint64_t id) const;

  // The type that it was last given with, or 0 if the kernel holds none. The
  // root is a directory.
  mode_t TypeOf(uint64_t id) const;

  // How many lookups of it the kernel has, 0 if it holds none. The kernel does
  // not count those of the root, which has 0 and is always held. Another thread
  // may add or take back one at any moment.
  uint64_t LookupsOf(uint64_t id) const;

  // The kernel may write the node numbered `id` with no request for it, from a
  // reply that is yet to be sent until the node's last forget. Nothing if the
  // kernel does not hold it, as it does any that it opens.
  void NoteUnseenWrites(uint64_t id);
  // Whether NoteUnseenWrites was called since the kernel last came to hold it.
  // A node that took the number of another has what was noted of both.
  bool MayChangeUnseen(uint64_t id) const;

  // Calls `visit` with the number of each node, the node and its lookups, in no
  // order and without the root. Those that come or go meanwhile may be left
  // out. One that goes may also be visited after its last forget, with the
  // lookups that it had, and its number may be another's by then: only the
  // object is sure to be there. `visit` may call the methods here. This reads
  // all of the nodes, and each part of them (nodes_) under its lock, which at
  // 60,000 in one takes milliseconds.
  void ForEachNode(
      absl::FunctionRef<void(uint64_t id, Node &node, uint64_t lookups)> visit)
      const;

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
    bool may_change_unseen = false;
  };
  // Those that one CPU has opened, and the last number that it gave.
  struct OpenFiles {
    bedrock::SteadyMap<uint64_t, absl_nullable std::unique_ptr<OpenFile>> files;
    uint64_t last = 0;
  };

  Node &root_;
  // By number.
  bedrock::Sharded<bedrock::SteadyMap<uint64_t, HeldNode>> nodes_;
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
  // Most LOOKUPs give the node that is there. What is not written stays with
  // the other CPUs, whose requests read it. The one before goes with the
  // argument, after the lock.
  if (held.node != node) held.node.swap(node);
  ++held.lookups;
  if (held.type != type) held.type = type;
}

template <typename Node, typename OpenFile>
std::vector<absl_nonnull NodeRef<Node>> KernelHolds<Node, OpenFile>::Forget(
    std::span<const dcfs::ForgetOne> forgets) {
  std::vector<absl_nonnull NodeRef<Node>> gone;
  gone.reserve(forgets.size());
  for (const dcfs::ForgetOne &forget : forgets) {
    auto &shard = nodes_.Of(forget.nodeid);
    absl::MutexLock lock(shard.mutex);
    HeldNode *held = shard.value.Find(forget.nodeid);
    if (held == nullptr) continue;
    if (forget.nlookup < held->lookups) {
      held->lookups -= forget.nlookup;
      continue;
    }
    gone.push_back(std::move(held->node));
    shard.value.Take(forget.nodeid);
  }
  return gone;
}

template <typename Node, typename OpenFile>
absl_nullable NodeRef<Node> KernelHolds<Node, OpenFile>::FindNode(
    uint64_t id) const {
  if (id == FUSE_ROOT_ID) return Borrowed(root_);
  const auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  const HeldNode *held = shard.value.Find(id);
  return held == nullptr ? nullptr : held->node;
}

template <typename Node, typename OpenFile>
mode_t KernelHolds<Node, OpenFile>::TypeOf(uint64_t id) const {
  if (id == FUSE_ROOT_ID) return S_IFDIR;
  const auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  const HeldNode *held = shard.value.Find(id);
  return held == nullptr ? 0 : held->type;
}

template <typename Node, typename OpenFile>
uint64_t KernelHolds<Node, OpenFile>::LookupsOf(uint64_t id) const {
  const auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  const HeldNode *held = shard.value.Find(id);
  return held == nullptr ? 0 : held->lookups;
}

template <typename Node, typename OpenFile>
void KernelHolds<Node, OpenFile>::NoteUnseenWrites(uint64_t id) {
  auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  HeldNode *held = shard.value.Find(id);
  if (held != nullptr) held->may_change_unseen = true;
}

template <typename Node, typename OpenFile>
bool KernelHolds<Node, OpenFile>::MayChangeUnseen(uint64_t id) const {
  const auto &shard = nodes_.Of(id);
  absl::MutexLock lock(shard.mutex);
  const HeldNode *held = shard.value.Find(id);
  return held != nullptr && held->may_change_unseen;
}

template <typename Node, typename OpenFile>
void KernelHolds<Node, OpenFile>::ForEachNode(
    absl::FunctionRef<void(uint64_t id, Node &node, uint64_t lookups)> visit)
    const {
  for (size_t part = 0; part < decltype(nodes_)::kShards; ++part) {
    // Visited after the lock, because `visit` may take it.
    std::vector<std::pair<uint64_t, HeldNode>> all;
    {
      const auto &shard = nodes_.At(part);
      absl::MutexLock lock(shard.mutex);
      all.reserve(shard.value.size());
      shard.value.ForEach([&all](uint64_t id, const HeldNode &held) {
        all.emplace_back(id, held);
      });
    }
    for (auto &[id, held] : all) {
      // Let go of after its visit, and not after all of them.
      HeldNode visited = std::move(held);
      visit(id, *visited.node, visited.lookups);
    }
  }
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
  shard.value.files[handle] = std::move(file);
  return handle;
}

template <typename Node, typename OpenFile>
OpenFile *absl_nullable KernelHolds<Node, OpenFile>::FindOpenFile(
    uint64_t handle) const {
  const auto &shard = open_files_.At(handle);
  absl::MutexLock lock(shard.mutex);
  const std::unique_ptr<OpenFile> *open = shard.value.files.Find(handle);
  return open == nullptr ? nullptr : open->get();
}

template <typename Node, typename OpenFile>
absl_nullable std::unique_ptr<OpenFile>
KernelHolds<Node, OpenFile>::TakeOpenFile(uint64_t handle) {
  auto &shard = open_files_.At(handle);
  absl::MutexLock lock(shard.mutex);
  return shard.value.files.Take(handle).value_or(nullptr);
}

}  // namespace fusewire

#endif  // FUSEWIRE_KERNEL_HOLDS_H_
