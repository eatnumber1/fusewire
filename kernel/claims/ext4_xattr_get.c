// SPDX-License-Identifier: GPL-2.0-only
/* What ext4 answers when it is asked for an extended attribute: claims for the
 * prover of bedrock. vfs_getxattr gives what it gives (getxattr.c).
 */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/capability.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/mbcache.h>
#include <linux/quotaops.h>
#include <linux/iversion.h>
#if __has_include(<kunit/static_stub.h>)
#include <kunit/static_stub.h>
#endif
#include "ext4_jbd2.h"
#include "ext4.h"
/* clang-format on */

/* None of this copies anything to the caller. */
#define NOTES_ARE_ANY
#include "caller_memory.h"
#include "xattr_value.h"

/* What the rest of ext4 and of the kernel does, which is given no memory of the
 * caller's. Owed by each: that it writes nothing there.
 */
#undef strlen
#define strlen(name) ((size_t)reads_name())
#undef strnlen
#define strnlen(name, size) ((size_t)reads_name())
#undef memcmp
#define memcmp(one, other, size) reads_name()
#undef kfree
#define kfree(memory) ((void)ELSEWHERE)
#undef pr_warn_once
#define pr_warn_once(text) ((void)ELSEWHERE)
#undef down_read
#define down_read(lock) ((void)ELSEWHERE)
#undef up_read
#define up_read(lock) ((void)ELSEWHERE)
#define inode_lock_nested(inode, class) ((void)ELSEWHERE)
#define inode_unlock(inode) ((void)ELSEWHERE)
#define lock_buffer(block) ((void)ELSEWHERE)
#define unlock_buffer(block) ((void)ELSEWHERE)
#define brelse(block) ((void)ELSEWHERE)
#define iput(inode) ((void)ELSEWHERE)
/* Of ext4_put_ea_inode, which 7.4 has beside the rest: who is the last. */
#define iput_if_not_last(inode) (ELSEWHERE != 0)
#undef llist_add
#define llist_add(node, list) (ELSEWHERE != 0)
#undef WARN_ON_ONCE
#define WARN_ON_ONCE(condition) (ELSEWHERE != 0)
#define schedule_delayed_work(work, delay) (ELSEWHERE != 0)
#define mb_cache_entry_create(cache, flags, key, value, reusable) ELSEWHERE
#define __ext4_error(...) ((void)ELSEWHERE)
#define __ext4_error_inode(...) ((void)ELSEWHERE)
#define __ext4_warning_inode(...) ((void)ELSEWHERE)
#define ext4_chksum(seed, from, size) ((void)(from), (u32)ELSEWHERE)
/* Bits that assembly reads and sets. */
#define buffer_verified(block) (ELSEWHERE != 0)
#define set_buffer_verified(block) ((void)ELSEWHERE)
#define ext4_forced_shutdown(super) (ELSEWHERE != 0)
#define ext4_test_inode_state(inode, bit) (ELSEWHERE != 0)
#define ext4_set_inode_state(inode, bit) ((void)ELSEWHERE)
/* A block of the disk, or an error. */
#define ext4_sb_bread(super, block, flags) \
  ((void)ELSEWHERE, (struct buffer_head *)any_memory())
#define ext4_get_inode_loc(inode, place)       \
  ((place)->offset = (unsigned long)ELSEWHERE, \
   (place)->bh = (struct buffer_head *)any_memory(), any_error())
/* An inode, or an error. Owed by fs/ext4/inode.c: it is none of the notes. */
struct inode *any_inode(void);
struct inode *any_inode(void) { return NULL; }
bool is_an_inode(struct inode *returned);
bool is_an_inode(struct inode *returned) {
  return (returned != NULL) & IS_NO_NOTE(returned, sizeof(*returned));
}
#undef ext4_iget
#define ext4_iget(super, number, flags) ((void)ELSEWHERE, any_inode())
/* Its times and its version are of the inode alone. */
#define inode_set_ctime(inode, seconds, rest) ((void)ELSEWHERE)
#define inode_set_iversion_raw(inode, version) ((void)ELSEWHERE)
#define inode_peek_iversion_raw(inode) ((u64)ELSEWHERE)
/* A length may change meanwhile. Owed by who makes an inode: a block of it has
 * from 2^10 to 2^16 bytes.
 */
loff_t reads_size(const struct inode *inode);
loff_t reads_size(const struct inode *inode) { return 0; }
bool has_blocks(const struct inode *inode);
bool has_blocks(const struct inode *inode) {
  return (inode->i_blkbits >= 10) & (inode->i_blkbits <= 16);
}
bool reads_size_then(const struct inode *inode, loff_t returned);
bool reads_size_then(const struct inode *inode, loff_t returned) {
  return begins() & has_blocks(inode);
}
#define i_size_read(inode) reads_size(inode)
/* The blocks of an inode. It sets the addresses that it is given room for. */
int reads_blocks(struct buffer_head **blocks);
int reads_blocks(struct buffer_head **blocks) { return 0; }
bool reads_blocks_then(struct buffer_head **blocks, int returned);
bool reads_blocks_then(struct buffer_head **blocks, int returned) {
  return begins() & ((returned == 0) | IS_ERROR(returned));
}
#define ext4_bread_batch(inode, first, count, waits, blocks) \
  reads_blocks(blocks)
#undef kmalloc_array
#define kmalloc_array(count, size, flags) ((void)ELSEWHERE, any_memory())
#undef kmalloc_objs
#define kmalloc_objs(object, count, flags) ((void)ELSEWHERE, any_memory())

#include "xattr.c"

/* The functions on the way that have loops, each with a claim of its own. */
#define OF_CHECK                                                               \
  struct inode *inode, struct buffer_head *bh, struct ext4_xattr_entry *entry, \
      void *end, void *value_start, const char *function, unsigned int line
GIVES_NO_MEMORY(check_xattrs, (OF_CHECK), (OF_CHECK, int returned))
COPIES_NOTHING(check_xattrs, (OF_CHECK),
               (inode, bh, entry, end, value_start, function, line))
#define OF_SEARCH                                                   \
  struct inode *inode, struct ext4_xattr_entry **pentry, void *end, \
      int name_index, const char *name, int sorted
GIVES_ONLY(xattr_find_entry, (OF_SEARCH), (OF_SEARCH, int returned),
           IS_NO_NOTE(pentry, sizeof(*pentry)) &&
               bedrock_is_object(pentry, sizeof(*pentry)))
COPIES_NOTHING(xattr_find_entry, (OF_SEARCH),
               (inode, pentry, end, name_index, name, sorted))
#define OF_HASHES                                                       \
  struct inode *ea_inode, struct ext4_xattr_entry *entry, void *buffer, \
      size_t size
GIVES_NO_MEMORY(ext4_xattr_inode_verify_hashes, (OF_HASHES),
                (OF_HASHES, int returned))
COPIES_NOTHING(ext4_xattr_inode_verify_hashes, (OF_HASHES),
               (ea_inode, entry, buffer, size))

/* A value that has an inode of its own. Its caller looks at the size. */
#define OF_READ struct inode *ea_inode, void *buf, size_t size
bool ext4_xattr_inode_read_first(OF_READ);
bool ext4_xattr_inode_read_first(OF_READ) {
  return (begins() & has_blocks(ea_inode) & (size <= EXT4_XATTR_SIZE_MAX)) &&
         HAS_ROOM(buf, size);
}
bool ext4_xattr_inode_read_then(OF_READ, int returned);
bool ext4_xattr_inode_read_then(OF_READ, int returned) {
  return begins() & ((returned == 0) | IS_ERROR(returned));
}
/* When the next block is given back. */
bool has_read(int ret);
bool has_read(int ret) { return begins() & ((ret == 0) | IS_ERROR(ret)); }
/* When the next block is copied. */
bool is_at_block(void *buf, size_t size, int blocksize, int bh_count,
                 int tail_size, int i);
bool is_at_block(void *buf, size_t size, int blocksize, int bh_count,
                 int tail_size, int i) {
  return (i >= 0) & (i <= bh_count) & (bh_count <= 1 << 14) &
         (blocksize >= 1024) & (blocksize <= 65536) &
         ((blocksize & (blocksize - 1)) == 0) & (tail_size > 0) &
         (tail_size <= blocksize) &
         ((bh_count == 0) |
          ((long)blocksize * (bh_count - 1) + tail_size == (long)size));
}
/* With a way for each size of a block, as the solver has no answer about a
 * product of two numbers that may be any.
 */
#define IF_OF(bits)                  \
  if (ea_inode->i_blkbits == (bits)) \
    return ext4_xattr_inode_read(ea_inode, buf, size);
static __always_inline int reads_inode(OF_READ) {
  IF_OF(10)
  IF_OF(11)
  IF_OF(12)
  IF_OF(13)
  IF_OF(14)
  IF_OF(15)
  return ext4_xattr_inode_read(ea_inode, buf, size);
}
#define ext4_xattr_inode_read(ea_inode, buf, size) \
  reads_inode(ea_inode, buf, size)
COPIES_NOTHING(ext4_xattr_inode_read, (OF_READ), (ea_inode, buf, size))
#undef ext4_xattr_inode_read

#define OF_EXT4                                                        \
  struct inode *inode, int name_index, const char *name, void *buffer, \
      size_t buffer_size
#define OF_EXT4_GET(get)                                                    \
  GIVES_VALUE(get, buffer, buffer_size, (OF_EXT4), (OF_EXT4, int returned)) \
  OF_VALUE(get, buffer_size, (OF_EXT4),                                     \
           (inode, name_index, name, buffer, buffer_size))
/* In the inode, in a block of its own, and wherever it is. */
OF_EXT4_GET(ext4_xattr_ibody_get)
OF_EXT4_GET(ext4_xattr_block_get)
OF_EXT4_GET(ext4_xattr_get)
CLEARS_ONE_MORE(ext4_xattr_get, buffer, buffer_size, (OF_EXT4),
                (inode, name_index, name, buffer, buffer_size))
