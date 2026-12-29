// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_LOOPBACK_SOURCE_NODES_H_
#define EXAMPLES_LOOPBACK_SOURCE_NODES_H_

#include <sys/stat.h>
#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "absl/base/call_once.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/fd.h"
#include "bedrock/steady_map.h"
#include "examples/loopback/closer.h"
#include "examples/loopback/source_handles.h"
#include "fusewire/backing_file.h"
#include "fusewire/file_system.h"
#include "fusewire/node_ref.h"
#include "ringwork/inbox.h"

namespace loopback {

// clang needs it for the `!mutex_` of an annotation.
using co::operator!;

// A device and an inode number.
using Identity = std::pair<dev_t, ino_t>;

inline Identity IdentityOf(const struct stat &st) {
  return {st.st_dev, st.st_ino};
}

class SourceNodes;
class SourceNode;

using Entry = fusewire::Entry<SourceNode>;
using NodeRef = fusewire::NodeRef<SourceNode>;

// What the kernel knows an object of the source by. The O_PATH descriptor
// keeps the object's inode number from being given to another one for as long
// as the kernel may name it.
class SourceNode final {
 public:
  SourceNode(SourceNodes &nodes, bedrock::FileDescriptor fd, Identity identity,
             uint64_t id, uint32_t generation)
      : nodes_(nodes),
        fd_(std::move(fd)),
        identity_(std::move(identity)),
        id_(id),
        generation_(generation) {}
  SourceNode(const SourceNode &) = delete;
  SourceNode &operator=(const SourceNode &) = delete;
  SourceNode(SourceNode &&) = delete;
  SourceNode &operator=(SourceNode &&) = delete;
  ~SourceNode();

  const bedrock::FileDescriptor &fd() const { return fd_; }
  const Identity &identity() const { return identity_; }
  uint64_t id() const { return id_; }
  uint32_t generation() const { return generation_; }
  // What an open of this regular file gives as Opened::backing_id. The same
  // each time, as the kernel wants of opens that last at the same time.
  std::optional<int32_t> BackingId();

 private:
  void Back(const bedrock::FileDescriptor &device);

  SourceNodes &nodes_;
  bedrock::FileDescriptor fd_;
  const Identity identity_;
  const uint64_t id_;
  const uint32_t generation_;
  absl::once_flag backed_;
  // Made by the first BackingId, if the kernel takes the file.
  std::optional<fusewire::BackingFile> backing_;
};

// The objects that the kernel can name, each once: two names of a file lead to
// one node. Any thread may call each method. It outlives the nodes.
class SourceNodes {
 public:
  // Of the file system that has `root`, an O_PATH descriptor. `handles`, if
  // there are any, find the objects of that file system. `closer` outlives
  // this.
  static absl::StatusOr<absl_nonnull std::unique_ptr<SourceNodes>> Of(
      bedrock::FileDescriptor root, std::optional<SourceHandles> handles,
      Closer &closer);
  SourceNodes(const SourceNodes &) = delete;
  SourceNodes &operator=(const SourceNodes &) = delete;
  SourceNodes(SourceNodes &&) = delete;
  SourceNodes &operator=(SourceNodes &&) = delete;
  ~SourceNodes() = default;

  // Has the kernel read and write the files that are opened from now on itself,
  // where it can. `device` is the FUSE device, whose kernel granted
  // kPassthrough, and outlives this. Before a request is served.
  void LetKernelRead(const bedrock::FileDescriptor &device) {
    passthrough_ = &device;
  }

  // The node of the served directory.
  SourceNode &root() { return root_; }

  // Whether an object is found by its node id after the kernel forgot it, and
  // after this process has ended.
  bool Lasting() const { return handles_.has_value(); }

  // Whether the object is on the root's file system, and that is ext4, which
  // answers for its attributes from memory.
  bool OnLocalRoot(const SourceNode &node) const {
    return Lasting() && node.identity().first == device_;
  }

  // The node of the object `identity`, or null if the kernel can't name it.
  absl_nullable NodeRef Find(const Identity &identity)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  // The entry of the object behind the O_PATH descriptor `fd`. It may block.
  absl::StatusOr<Entry> Enter(bedrock::FileDescriptor fd)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // The entry of the object numbered `id`, which the kernel may not know. It
  // may block.
  absl::StatusOr<Entry> EnterId(uint64_t id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

 private:
  friend class SourceNode;

  // `first` is the first node id of next_.
  SourceNodes(bedrock::FileDescriptor root, const Identity &identity,
              std::optional<SourceHandles> handles, Closer &closer,
              uint64_t first);

  // The node of `fd`, a new one unless another thread has just made it.
  absl_nonnull NodeRef Add(bedrock::FileDescriptor fd, const Identity &identity,
                           uint32_t generation)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // For the end of a node.
  void Drop(const Identity &identity, bedrock::FileDescriptor fd)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  const dev_t device_;  // the root's
  const std::optional<SourceHandles> handles_;
  Closer &closer_;
  // The FUSE device, or null without passthrough.
  const bedrock::FileDescriptor *absl_nullable passthrough_ = nullptr;
  absl::Mutex mutex_;
  // All but the root.
  bedrock::SteadyMap<Identity, std::weak_ptr<SourceNode>> by_identity_
      ABSL_GUARDED_BY(mutex_);
  // The node id of the next object that has none of its own: with handles_, an
  // object of the root's file system has its inode number. This process gives
  // none twice, so such an entry needs no generation. An NFS client may still
  // hold a handle that an earlier process gave out, which must not name another
  // file now: each process starts at the nanosecond of its start, which no
  // earlier one has counted to unless the clock was set back, and which is
  // above every inode number of ext4.
  uint64_t next_ ABSL_GUARDED_BY(mutex_);
  // Last: its end uses the members above.
  SourceNode root_;
};

// The entry that names `node`, whose attributes are `st`.
Entry EntryOf(absl_nonnull NodeRef node, const struct stat &st);

}  // namespace loopback

#endif  // EXAMPLES_LOOPBACK_SOURCE_NODES_H_
