// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How the server and the file system hold a node.
#ifndef FUSEWIRE_NODE_REF_H_
#define FUSEWIRE_NODE_REF_H_

#include <memory>
#include <utility>

#include "absl/base/nullability.h"

namespace fusewire {

// A node that stays for as long as anyone has this.
//
// The server lets go of a node at the kernel's last forget of it. Another
// thread may be answering a lookup with it then, or a LOOKUP by file handle may
// use it (fs/fuse/inode.c:fuse_get_dentry, Linux v6.18). A new node may also
// get the number of one that a request still uses. The file system
// hears that the kernel is done with a node only afterwards (HasForgotten).
template <typename Node>
// Shared: a reply, the server's table or a request may be the last to use it.
using NodeRef = std::shared_ptr<Node>;

// A new node, which goes with the last NodeRef of it.
template <typename Node, typename... Args>
absl_nonnull NodeRef<Node> MakeNode(Args &&...args) {
  // Shared for NodeRef's reason.
  return std::make_shared<Node>(std::forward<Args>(args)...);
}

// `node`, which its owner keeps for longer than any NodeRef of it, such as one
// that is a member of the file system. It counts nothing, so a std::weak_ptr of
// it is always expired.
template <typename Node>
absl_nonnull NodeRef<Node> Borrowed(Node &node) {
  return NodeRef<Node>(NodeRef<Node>(), &node);
}

}  // namespace fusewire

#endif  // FUSEWIRE_NODE_REF_H_
