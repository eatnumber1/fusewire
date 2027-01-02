// SPDX-License-Identifier: GPL-2.0-only
/* That btrfs's getattr copies nothing to the caller of a system call. */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/kernel.h>
#include <linux/bio.h>
#include <linux/blk-cgroup.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/highmem.h>
#include <linux/time.h>
#include <linux/init.h>
#include <linux/string.h>
#include <linux/backing-dev.h>
#include <linux/writeback.h>
#include <linux/compat.h>
#include <linux/xattr.h>
#include <linux/posix_acl.h>
#include <linux/falloc.h>
#include <linux/slab.h>
#include <linux/ratelimit.h>
#include <linux/btrfs.h>
#include <linux/blkdev.h>
#include <linux/posix_acl_xattr.h>
#include <linux/uio.h>
#include <linux/magic.h>
#include <linux/iversion.h>
#include <linux/swap.h>
#include <linux/migrate.h>
#include <linux/sched/mm.h>
#include <linux/iomap.h>
#include <linux/unaligned.h>
#include "misc.h"
#include "ctree.h"
#include "disk-io.h"
#include "transaction.h"
#include "btrfs_inode.h"
#include "ordered-data.h"
#include "xattr.h"
#include "tree-log.h"
#include "bio.h"
#include "compression.h"
#include "locking.h"
#include "props.h"
#include "qgroup.h"
#include "delalloc-space.h"
#include "block-group.h"
#include "space-info.h"
#include "zoned.h"
#include "subpage.h"
#include "inode-item.h"
#include "fs.h"
#include "accessors.h"
#include "extent-tree.h"
#include "root-tree.h"
#include "defrag.h"
#include "dir-item.h"
#include "file-item.h"
#include "uuid-tree.h"
#include "ioctl.h"
#include "file.h"
#include "acl.h"
#include "relocation.h"
#include "verity.h"
#include "super.h"
#include "orphan.h"
#include "backref.h"
#include "raid-stripe-tree.h"
#include "fiemap.h"
/* clang-format on */

#include "caller_memory.h"

/* Owed by fs/stat.c, whose claim is fills_copy_nothing: they copy nothing. */
#define generic_fillattr(idmap, request_mask, inode, stat) ((void)ELSEWHERE)
#define fill_mg_cmtime(stat, request_mask, inode) ((void)ELSEWHERE)
#define generic_fill_statx_atomic_writes(stat, least, most, best) \
  ((void)(least), (void)(most), (void)(best), (void)ELSEWHERE)

/* Owed by fs/stat.c: it copies nothing. */
#undef inode_get_bytes
#define inode_get_bytes(inode) ((loff_t)ELSEWHERE)

#include "inode.c"

GETATTR_COPIES_NOTHING(btrfs_getattr)
