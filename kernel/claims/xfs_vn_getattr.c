// SPDX-License-Identifier: GPL-2.0-only
/* That XFS's getattr copies nothing to the caller of a system call. */
/* The order is that of the kernel. */
/* clang-format off */
#if __has_include("xfs.h")
#include "xfs.h"
#else
#include "xfs_platform.h"
#endif
#include "xfs_fs.h"
#include "xfs_shared.h"
#include "xfs_format.h"
#include "xfs_log_format.h"
#include "xfs_trans_resv.h"
#include "xfs_mount.h"
#include "xfs_inode.h"
#include "xfs_acl.h"
#include "xfs_quota.h"
#include "xfs_da_format.h"
#include "xfs_da_btree.h"
#include "xfs_attr.h"
#include "xfs_trans.h"
#include "xfs_trans_space.h"
#include "xfs_bmap_btree.h"
#include "xfs_trace.h"
#include "xfs_icache.h"
#include "xfs_symlink.h"
#include "xfs_dir2.h"
#include "xfs_iomap.h"
#include "xfs_error.h"
#include "xfs_ioctl.h"
#include "xfs_xattr.h"
#include "xfs_file.h"
#include "xfs_bmap.h"
#include "xfs_zone_alloc.h"
#include <linux/posix_acl.h>
#include <linux/security.h>
#include <linux/iversion.h>
#include <linux/fiemap.h>
/* clang-format on */

#include "caller_memory.h"

#undef trace_xfs_getattr
#define trace_xfs_getattr(inode) ((void)ELSEWHERE)
/* Owed by fs/xfs/xfs_inode.c: they copy nothing. */
bool xfs_is_always_cow_inode(const struct xfs_inode *ip) { return ELSEWHERE; }
xfs_extlen_t xfs_get_extsz_hint(struct xfs_inode *ip) {
  return (xfs_extlen_t)ELSEWHERE;
}
unsigned int xfs_inode_alloc_unitsize(struct xfs_inode *ip) {
  return (unsigned int)ELSEWHERE;
}
/* And by fs/xfs/xfs_mount.c. Linux 7.4 calls it. */
#define xfs_calc_group_awu_align_max(mount, type) \
  ((void)(mount), (void)(type), (xfs_extlen_t)ELSEWHERE)
/* Owed by fs/stat.c, whose claim is fills_copy_nothing: they copy nothing. */
#define generic_fillattr(idmap, request_mask, inode, stat) ((void)ELSEWHERE)
#define fill_mg_cmtime(stat, request_mask, inode) ((void)ELSEWHERE)
#define generic_fill_statx_atomic_writes(stat, least, most, best) \
  ((void)(least), (void)(most), (void)(best), (void)ELSEWHERE)

/* Any inode, with any flags, on any device. So the solver has no chain of
 * pointers to follow through what was written meanwhile.
 */
#define d_inode(entry) ((struct inode *)any_memory())
#define xfs_has_v3inodes(mount) ((void)(mount), ELSEWHERE != 0)
#define xfs_is_cow_inode(inode) ((void)(inode), ELSEWHERE != 0)
#define xfs_inode_can_hw_atomic_write(inode) ((void)(inode), ELSEWHERE != 0)
#define xfs_inode_can_sw_atomic_write(inode) ((void)(inode), ELSEWHERE != 0)
#undef XFS_IS_REALTIME_INODE
#define XFS_IS_REALTIME_INODE(inode) ((void)(inode), ELSEWHERE != 0)
#define bdev_dma_alignment(device) ((void)(device), (unsigned int)ELSEWHERE)
#define bdev_logical_block_size(device) \
  ((void)(device), (unsigned int)ELSEWHERE)
/* A bit that assembly reads. */
#define xfs_is_shutdown(mount) ((void)(mount), ELSEWHERE != 0)
/* A length is read again while it changes. */
#define XFS_ISIZE(inode) ((xfs_fsize_t)ELSEWHERE)
/* Owed by who mounts: each of these shifts is that of a number. */
#undef XFS_FSB_TO_B
#define XFS_FSB_TO_B(mount, blocks) ((void)(blocks), (xfs_fsize_t)ELSEWHERE)
#undef XFS_FSB_TO_BB
#define XFS_FSB_TO_BB(mount, blocks) ((void)(blocks), (xfs_daddr_t)ELSEWHERE)
#define m_allocsize_log m_allocsize_log % 32

#include "xfs_iops.c"

GETATTR_COPIES_NOTHING(xfs_vn_getattr)

/* A part of it with a claim of its own, as it has many ways. Its kstat has a
 * name of its own here: what holds on the way is of the one named stat.
 */
bool is_apart_there(struct kstat *given);
bool is_apart_there(struct kstat *given) { return is_apart(given); }
bool has_reported(struct xfs_inode *ip, struct kstat *stat);
bool has_reported(struct xfs_inode *ip, struct kstat *stat) { return begins(); }
#define OF_REPORT struct xfs_inode *ip, struct kstat *given
#define OF_LIMITS(name, limit, holds) \
  bool name(OF_REPORT);               \
  bool name(OF_REPORT) {              \
    unsigned int most = limit;        \
                                      \
    return begins() & (holds);        \
  }
OF_LIMITS(xfs_atomic_write_copies_nothing,
          (xfs_report_atomic_write(ip, given), 0), !most)
/* Each a little wrong, to see that the prover finds it. */
OF_LIMITS(xfs_writes_none_atomically, xfs_get_atomic_write_max(ip), !most)
OF_LIMITS(xfs_writes_any_atomically, xfs_get_atomic_write_max(ip), most != 0)
