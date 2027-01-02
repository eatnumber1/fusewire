// SPDX-License-Identifier: GPL-2.0-only
/* That btrfs's statfs copies nothing to the caller of a system call. */
#include <linux/backing-dev.h>
#include <linux/blkdev.h>
#include <linux/btrfs.h>
#include <linux/compat.h>
#include <linux/crc32c.h>
#include <linux/ctype.h>
#include <linux/fs.h>
#include <linux/fs_parser.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/magic.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/parser.h>
#include <linux/ratelimit.h>
#include <linux/security.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/string.h>
#include <linux/time.h>
#include <linux/trace_events.h>
#include <linux/writeback.h>
#include <trace/events/btrfs.h>

#include "accessors.h"
#include "backref.h"
#include "bio.h"
#include "block-group.h"
#include "btrfs_inode.h"
#include "compression.h"
#include "ctree.h"
#include "defrag.h"
#include "delayed-inode.h"
#include "dev-replace.h"
#include "dir-item.h"
#include "direct-io.h"
#include "discard.h"
#include "disk-io.h"
#include "export.h"
#include "extent-tree.h"
#include "free-space-cache.h"
#include "fs.h"
#include "ioctl.h"
#include "kstatfs.h"
#include "messages.h"
#include "props.h"
#include "qgroup.h"
#include "raid56.h"
#include "scrub.h"
#include "space-info.h"
#include "super.h"
#include "sysfs.h"
#include "tests/btrfs-tests.h"
#include "transaction.h"
#include "verity.h"
#include "xattr.h"
#include "zoned.h"

/* Room for `count` of `size` bytes, or none. Owed by mm/slub.c: it is no part
 * of what is in use, so of no note. And it has none for more than INT_MAX.
 */
unsigned long allocates(unsigned long count, unsigned long size);
unsigned long allocates(unsigned long count, unsigned long size) { return 0; }
bool allocates_then(unsigned long count, unsigned long size,
                    unsigned long returned);
bool allocates_then(unsigned long count, unsigned long size,
                    unsigned long returned) {
  return (returned == 0) |
         ((count <= INT_MAX) &
          are_apart(returned, count * size, &copied, sizeof(copied)));
}
#undef kmalloc_array
#define kmalloc_array(count, size, flags) \
  ((void)ELSEWHERE, (void *)allocates(count, size))
#undef kmalloc_objs
#define kmalloc_objs(of, count) \
  ((__typeof__(of) *)kmalloc_array(count, sizeof(of), GFP_KERNEL))
/* Nor does it copy anything when it takes that back. */
#undef kfree
#define kfree(room) ((void)(room))
#undef AUTO_KFREE
#define AUTO_KFREE(room) *room = NULL
/* Owed by btrfs: each row of its table of volumes.c asks for a device or more
 * and has a copy or more, and a sector has less than 2^32 bytes.
 */
#define devs_min devs_min % 255 + 1
#define btrfs_bg_type_to_factor(flags) ((u8)ELSEWHERE % 255 + 1)
#define sectorsize_bits sectorsize_bits % 32
/* Other threads may have their turn there. */
#undef smp_mb
#define smp_mb() ((void)ELSEWHERE)
#undef test_bit
#define test_bit(bit, of) ((void)(of), ELSEWHERE & 1)
#define rcu_read_lock() ((void)ELSEWHERE)
#define rcu_read_unlock() ((void)ELSEWHERE)
/* A bool of any memory is 0 or 1, which the prover can't know of a load. */
#define full flags & 1
#define temp_fsid num_devices & 1
/* Owed by lib/sort.c, and by btrfs_cmp_device_free_bytes that it is given: they
 * copy nothing, and change only the rows.
 */
#define sort(from, count, size, compares, swaps) ((void)ELSEWHERE)
/* Owed by btrfs: they copy nothing. */
#define btrfs_account_ro_block_groups_free_space(space) ((u64)ELSEWHERE)
#define btrfs_bg_flags_to_raid_index(flags) \
  ((void)(flags), (enum btrfs_raid_types)ELSEWHERE)
#define btrfs_data_alloc_profile(info) ((u64)ELSEWHERE)
#define btrfs_sb(super) ((struct btrfs_fs_info *)any_memory())
#define d_inode(entry) ((struct inode *)any_memory())

#include "super.c"

#define OF_SPACE struct btrfs_fs_info *fs_info, u64 *free_bytes
/* The number that btrfs_calc_avail_data_space gives is a variable of its
 * caller. granted_of_a_whole_number shows that gives_a_number says no more.
 */
GIVES_ONLY(btrfs_calc_avail_data_space, (u64 * free_bytes),
           (OF_SPACE, int returned),
           bedrock_is_object(free_bytes, sizeof(*free_bytes)))
bool gives_a_number(u64 *free_bytes);
bool gives_a_number(u64 *free_bytes) {
  return begins() & are_apart((unsigned long)free_bytes, sizeof(*free_bytes),
                              &copied, sizeof(copied));
}
bool granted_of_a_whole_number(u64 *free_bytes);
bool granted_of_a_whole_number(u64 *free_bytes) {
  return gives_a_number(free_bytes);
}
/* What holds where its ways meet: it writes to the room that it has, which is
 * no note. In its first loop, in its second, and in the one in there.
 */
#define OF_ROOM                                                            \
  u64 *free_bytes, struct btrfs_device_info *devices_info, int nr_devices, \
      int num_stripes, int i
static __always_inline bool has_room(OF_ROOM) {
  return gives_a_number(free_bytes) & (nr_devices >= 0) & (num_stripes >= 0) &
         are_apart((unsigned long)devices_info,
                   nr_devices * sizeof(*devices_info), &copied, sizeof(copied));
}
#define HAS_ROOM has_room(free_bytes, devices_info, nr_devices, num_stripes, i)
bool goes_up(OF_ROOM);
bool goes_up(OF_ROOM) { return HAS_ROOM & (i >= 0) & (i <= nr_devices); }
bool goes_down(OF_ROOM);
bool goes_down(OF_ROOM) { return HAS_ROOM & (i == nr_devices - 1); }
bool is_at_one(OF_ROOM);
bool is_at_one(OF_ROOM) { return HAS_ROOM & (i == nr_devices - 1) & (i >= 0); }
bool takes_from(OF_ROOM, int j);
bool takes_from(OF_ROOM, int j) {
  return HAS_ROOM & (i == nr_devices - 1) & (i >= 0) & (j >= 0) &
         (j <= nr_devices);
}
COPIES_NOTHING(btrfs_calc_avail_data_space, (OF_SPACE), (fs_info, free_bytes))

/* `mixed` is a bool since Linux 7.2, which has this header. What is taken is a
 * byte, to say that it is one.
 */
#if __has_include(<linux/bpf_defs.h>)
#define MIXED unsigned char mixed
#else
#define MIXED int mixed
#endif
/* What holds where the ways of btrfs_statfs meet. */
bool adds_up(struct kstatfs *st, u32 bits, unsigned factor, MIXED);
bool adds_up(struct kstatfs *st, u32 bits, unsigned factor, MIXED) {
  return is_no_note(st) & (bits < 32) & (factor != 0) &
         ((mixed == 0) | (mixed == 1));
}
STATFS_COPIES_NOTHING(btrfs_statfs)
