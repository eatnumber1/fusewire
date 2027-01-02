// SPDX-License-Identifier: GPL-2.0-only
/* What btrfs answers when it is asked for an extended attribute: claims for the
 * prover of bedrock. vfs_getxattr gives what it gives (getxattr.c).
 */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/rwsem.h>
#include <linux/xattr.h>
#include <linux/security.h>
#include <linux/posix_acl_xattr.h>
#include <linux/iversion.h>
#include <linux/sched/mm.h>
#include "ctree.h"
#include "fs.h"
#include "messages.h"
#include "btrfs_inode.h"
#include "transaction.h"
#include "xattr.h"
#include "disk-io.h"
#include "props.h"
#include "locking.h"
#include "accessors.h"
#include "dir-item.h"
/* clang-format on */

/* None of this copies anything to the caller. */
#define NOTES_ARE_ANY
#include "caller_memory.h"
#include "xattr_value.h"

/* What the rest of btrfs and of the kernel does, which is given no memory of
 * the caller's. Owed by each: that it writes nothing there.
 */
#undef strlen
#define strlen(name) ((size_t)reads_name())
#undef strcmp
#define strcmp(one, other) reads_name()
/* Owed by fs/xattr.c: the prefix stands before the name. */
#define xattr_full_name(handler, name) ((const char *)any_memory())
#define btrfs_alloc_path() ((void)ELSEWHERE, (struct btrfs_path *)any_memory())
void btrfs_free_path(struct btrfs_path *path) { (void)ELSEWHERE; }
/* Bits that assembly reads and sets. */
#undef test_bit
#define test_bit(bit, bits) (ELSEWHERE != 0)
#undef set_bit
#define set_bit(bit, bits) ((void)ELSEWHERE)

/* How long the value of the item is that was found. The leaf is locked as long
 * as the path has it, so nobody changes that. Owed by fs/btrfs/ctree.c. The
 * kernel does not know this. It has the place of a size that was copied, as
 * nothing is copied here.
 */
#define found_size copied.size
#define btrfs_lookup_xattr(trans, root, path, number, name, size, mode) \
  (found_size = (u16)ELSEWHERE, (struct btrfs_dir_item *)any_memory())
#define btrfs_dir_data_len(leaf, item) ((u16)found_size)
#define btrfs_dir_name_len(leaf, item) ((u16)reads_name())
/* What the claims of read_extent_buffer show (btrfs_read_extent_buffer.c). */
#define OF_BUFFER void *to, unsigned long size, u16 found
void fills(OF_BUFFER);
void fills(OF_BUFFER) {}
bool fills_first(OF_BUFFER);
bool fills_first(OF_BUFFER) {
  return (begins() & (size <= U16_MAX) & IS_NO_NOTE(to, size) &
          (found == found_size)) &&
         bedrock_has_object(to, size);
}
bool fills_then(OF_BUFFER);
bool fills_then(OF_BUFFER) { return begins() & (found_size == found); }
#define read_extent_buffer(leaf, to, from, size) \
  fills(to, size, (u16)found_size)

#include "xattr.c"

#define OF_BTRFS \
  const struct inode *inode, const char *name, void *buffer, size_t size
GIVES_VALUE(btrfs_getxattr, buffer, size, (OF_BTRFS), (OF_BTRFS, int returned))
OF_VALUE(btrfs_getxattr, size, (OF_BTRFS), (inode, name, buffer, size))

/* Each handler of btrfs. */
#define OF_EACH                                                         \
  bool is_security, struct inode *inode, const char *name, void *value, \
      size_t size
static __always_inline int btrfs_handlers(OF_EACH) {
  return is_security
             ? btrfs_xattr_handler_get_security(NULL, NULL, inode, name, value,
                                                size)
             : btrfs_xattr_handler_get(NULL, NULL, inode, name, value, size);
}
GIVES_VALUE(btrfs_handlers, value, size, (OF_EACH), (OF_EACH, int returned))
OF_VALUE(btrfs_handlers, size, (OF_EACH),
         (is_security, inode, name, value, size))
CLEARS_ONE_MORE(btrfs_handlers, value, size, (OF_EACH),
                (is_security, inode, name, value, size))
