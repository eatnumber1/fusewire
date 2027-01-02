// SPDX-License-Identifier: GPL-2.0-only
/* What btrfs's ioctl writes to its caller's memory, for two commands. */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/kernel.h>
#include <linux/bio.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fsnotify.h>
#include <linux/pagemap.h>
#include <linux/highmem.h>
#include <linux/time.h>
#include <linux/string.h>
#include <linux/backing-dev.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/writeback.h>
#include <linux/compat.h>
#include <linux/security.h>
#include <linux/xattr.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/blkdev.h>
#include <linux/uuid.h>
#include <linux/btrfs.h>
#include <linux/uaccess.h>
#include <linux/iversion.h>
#include <linux/fileattr.h>
#include <linux/fsverity.h>
#include <linux/sched/xacct.h>
#include <linux/io_uring/cmd.h>
#include "ctree.h"
#include "disk-io.h"
#include "export.h"
#include "transaction.h"
#include "btrfs_inode.h"
#include "volumes.h"
#include "locking.h"
#include "backref.h"
#include "send.h"
#include "dev-replace.h"
#include "props.h"
#include "sysfs.h"
#include "qgroup.h"
#include "tree-log.h"
#include "compression.h"
#include "space-info.h"
#include "block-group.h"
#include "fs.h"
#include "accessors.h"
#include "extent-tree.h"
#include "root-tree.h"
#include "defrag.h"
#include "dir-item.h"
#include "uuid-tree.h"
#include "ioctl.h"
#include "file.h"
#include "scrub.h"
#include "super.h"
/* clang-format on */

#include "caller_memory.h"

/* Stand-in for strnlen. Owed by lib/string.c: it is at most `size`. What it
 * gives is noted, so that a claim can say that the text alone is copied.
 */
unsigned long lengths(unsigned long size);
unsigned long lengths(unsigned long size) { return 0; }
bool lengths_then(unsigned long size, unsigned long returned);
bool lengths_then(unsigned long size, unsigned long returned) {
  return returned <= size;
}
#undef strnlen
#define strnlen(from, size) (copied.note = lengths(size))
#undef btrfs_warn
#define btrfs_warn(owner, form, ...) ((void)(0, ##__VA_ARGS__), (void)ELSEWHERE)

#include "ioctl.c"

/* The header of the kernel says `long`; each file system writes an int. */
OF_IOCTL(getversion_sets_an_int_btrfs, btrfs_ioctl, FS_IOC_GETVERSION,
         SETS(answer, arg, 4))
/* The text of the label with no 0 after it, and never the last byte of the 256
 * of FSLABEL_MAX: a caller has to set what it reads beyond the text itself.
 */
OF_IOCTL(label_sets_its_text_btrfs, btrfs_ioctl, FS_IOC_GETFSLABEL,
         SETS(answer, arg, copied.note == 256 ? 255 : copied.note))
OF_IOCTL(label_sets_at_most_255_btrfs, btrfs_ioctl, FS_IOC_GETFSLABEL,
         SETS(answer, arg, copied.size) & (copied.size <= 255))
/* Each a little wrong, to see that the prover finds it. */
OF_IOCTL(getversion_sets_a_long_btrfs, btrfs_ioctl, FS_IOC_GETVERSION,
         SETS(answer, arg, 8))
OF_IOCTL(getversion_never_sets_it_btrfs, btrfs_ioctl, FS_IOC_GETVERSION,
         (answer != 0) & !copied.times)
OF_IOCTL(label_sets_a_0_after_it_btrfs, btrfs_ioctl, FS_IOC_GETFSLABEL,
         SETS(answer, arg, copied.note + 1))
OF_IOCTL(label_never_sets_it_btrfs, btrfs_ioctl, FS_IOC_GETFSLABEL,
         (answer != 0) & !copied.times)
OF_IOCTL(label_sets_at_most_254_btrfs, btrfs_ioctl, FS_IOC_GETFSLABEL,
         SETS(answer, arg, copied.size) & (copied.size <= 254))
