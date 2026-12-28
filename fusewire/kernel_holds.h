// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The nodes and the open files that the kernel holds: each is kept until the
// kernel lets go of it.
#ifndef FUSEWIRE_KERNEL_HOLDS_H_
#define FUSEWIRE_KERNEL_HOLDS_H_

#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <span>

#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "bedrock/sharded.h"
#include "fusewire/fuse_wire.h"

namespace fusewire {

// What a file system keeps for a node. It may be destroyed on the thread that
// reads the kernel's forgets, which its destructor must not block.
class Node {
 public:
  Node() = default;
  Node(const Node &) = delete;
  Node &operator=(const Node &) = delete;
  Node(Node &&) = delete;
  Node &operator=(Node &&) = delete;
  virtual ~Node();
};

// What a file system keeps for a file or a directory that a program has open.
class OpenFile {
 public:
  OpenFile() = default;
  OpenFile(const OpenFile &) = delete;
  OpenFile &operator=(const OpenFile &) = delete;
  OpenFile(OpenFile &&) = delete;
  OpenFile &operator=(OpenFile &&) = delete;
  virtual ~OpenFile();
};

// What the kernel holds of one connection. Any thread may call each method, and
// those that use different nodes or files seldom wait for each other.
class KernelHolds {
 public:
  // The kernel holds `root` from the start and never forgets it.
  explicit KernelHolds(absl_nonnull std::shared_ptr<Node> root);
  KernelHolds(const KernelHolds &) = delete;
  KernelHolds &operator=(const KernelHolds &) = delete;
  KernelHolds(KernelHolds &&) = delete;
  KernelHolds &operator=(KernelHolds &&) = delete;
  ~KernelHolds();

  // Counts a lookup of the node numbered `id`, for a reply that is yet to be
  // sent: the kernel may forget it before the sender goes on. If another node
  // had the number, `node` takes its place, and the kernel's forgets of both
  // count together, because they have only the number. `type` is the file type
  // that the reply gives it, as S_IFREG.
  void AddLookup(uint64_t id, mode_t type,
                 absl_nonnull std::shared_ptr<Node> node);
  // Takes back lookups, and lets go of each node that has none left. They are
  // taken one after another: another thread may see one forgotten and the next
  // not yet, and may add a lookup of a node that this has just let go of.
  void Forget(std::span<const dcfs::ForgetOne> forgets);
  // The node numbered `id`, or null if the kernel holds none.
  absl_nullable std::shared_ptr<Node> FindNode(uint64_t id) const;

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
    absl_nullable std::shared_ptr<Node> node;
    uint64_t lookups = 0;
    mode_t type = 0;
  };
  // Those that one CPU has opened, and the last number that it gave.
  struct OpenFiles {
    absl::flat_hash_map<uint64_t, std::unique_ptr<OpenFile>> files;
    uint64_t last = 0;
  };

  const std::shared_ptr<Node> root_;
  // By number.
  bedrock::Sharded<absl::flat_hash_map<uint64_t, HeldNode>> nodes_;
  // By the CPU that opened them, which is mostly the one that uses them. The
  // rest of a handle divided by the number of parts says which part has it.
  bedrock::Sharded<OpenFiles> open_files_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_KERNEL_HOLDS_H_
