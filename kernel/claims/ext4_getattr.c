// SPDX-License-Identifier: GPL-2.0-only
/* That ext4's getattr copies nothing to the caller of a system call. */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/fs.h>
#include "ext4_jbd2.h"
#include "ext4.h"
/* clang-format on */

#include "caller_memory.h"

/* Owed by fs/ext4/ext4_jbd2.c: it copies nothing. */
int ext4_inode_journal_mode(struct inode *inode) { return ELSEWHERE; }
/* Owed by fs/stat.c, whose claim is fills_copy_nothing: they copy nothing. */
#define generic_fillattr(idmap, request_mask, inode, stat) ((void)ELSEWHERE)
#define fill_mg_cmtime(stat, request_mask, inode) ((void)ELSEWHERE)
#define generic_fill_statx_atomic_writes(stat, least, most, best) \
  ((void)(least), (void)(most), (void)(best), (void)ELSEWHERE)

/* Any inode. So the solver has no chain of pointers to follow through what was
 * written meanwhile.
 */
#define d_inode(entry) ((struct inode *)any_memory())
/* Whether others set what verifies the file, which is read with a barrier. */
#define fsverity_active(inode) (ELSEWHERE != 0)
/* Whether the data is in the inode, and whether it has extents: bits that
 * assembly reads. Some functions of inode.c have a variable with the name of
 * the notes.
 */
static __always_inline bool any_bit(void) { return ELSEWHERE != 0; }
#define ext4_has_inline_data(inode) any_bit()
#define ext4_inode_can_atomic_write(inode) any_bit()
/* Owed by who mounts: a block has 2^9 bytes or up to 2^15 times as many, and
 * the shift of a cluster is that of a number.
 */
#define s_blocksize_bits s_blocksize_bits * 0 + 9 + (ELSEWHERE & 15)
#undef EXT4_C2B
#define EXT4_C2B(super, clusters) ((unsigned long long)ELSEWHERE)

#include "inode.c"

GETATTR_COPIES_NOTHING(ext4_getattr)
GETATTR_COPIES_NOTHING(ext4_file_getattr)

/* What the first claim shows. The second function calls the first. */
GIVES_NO_MEMORY(ext4_getattr, (OF_GETATTR), (OF_GETATTR, int returned))
