// SPDX-License-Identifier: GPL-2.0-only
/* That ext4's statfs copies nothing to the caller of a system call. */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/quotaops.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/blkdev.h>
#include <linux/kthread.h>
#include <linux/freezer.h>
#include <linux/iversion.h>
#include "ext4.h"
/* clang-format on */

#include "kstatfs.h"

/* Owed by fs/quota/dquot.c: they copy nothing. */
struct dquot *dqget(struct super_block *sb, struct kqid qid) {
  (void)ELSEWHERE;
  return any_memory();
}
void dqput(struct dquot *dquot) { (void)ELSEWHERE; }
/* Owed by lib/percpu_counter.c: it copies nothing. */
#define percpu_counter_sum_positive(counter) ((s64)ELSEWHERE)
#undef EXT4_C2B
#define EXT4_C2B(super, clusters) \
  ((void)(clusters), (unsigned long long)ELSEWHERE)
#define ext4_test_inode_flag(inode, flag) (ELSEWHERE != 0)
#define sb_has_quota_limits_enabled(sb, type) (ELSEWHERE != 0)
#define ext4_blocks_count(es) ((ext4_fsblk_t)ELSEWHERE)
#define ext4_r_blocks_count(es) ((ext4_fsblk_t)ELSEWHERE)

/* Owed by who mounts: a block has less than 2^32 bytes. */
#define s_blocksize_bits s_blocksize_bits % 32

#include "super.c"

STATFS_COPIES_NOTHING(ext4_statfs)
