// SPDX-License-Identifier: GPL-2.0-only
/* That XFS's statfs copies nothing to the caller of a system call. */
/* The order is that of the kernel. */
/* clang-format off */
#if __has_include("xfs.h")
#include "xfs.h"
#else
#include "xfs_platform.h"
#endif
#include "xfs_shared.h"
#include "xfs_format.h"
#include "xfs_log_format.h"
#include "xfs_trans_resv.h"
#include "xfs_sb.h"
#include "xfs_mount.h"
#include "xfs_inode.h"
#include "xfs_btree.h"
#include "xfs_bmap.h"
#include "xfs_icache.h"
#include "xfs_quota.h"
#include "xfs_rtbitmap.h"
/* clang-format on */

#include "kstatfs.h"

/* Any inode, on any mount. So the solver has no chain of pointers to follow
 * through what was written meanwhile.
 */
#undef XFS_M
#define XFS_M(super) ((struct xfs_mount *)any_memory())
#define d_inode(entry) ((struct inode *)any_memory())
#undef M_IGEO
#define M_IGEO(mount) ((struct xfs_ino_geometry *)any_memory())
/* Also one with a realtime part, which a kernel without CONFIG_XFS_RT, as that
 * of these claims, has not.
 */
#undef XFS_IS_REALTIME_MOUNT
#define XFS_IS_REALTIME_MOUNT(mount) ((void)(mount), ELSEWHERE != 0)
/* Owed by XFS and lib/percpu_counter.c: they copy nothing. */
#define xfs_inodegc_push(mount) ((void)ELSEWHERE)
#define xfs_sum_freecounter(mount, counter) ((s64)ELSEWHERE)
#undef percpu_counter_sum
#define percpu_counter_sum(counter) ((s64)ELSEWHERE)
#define xfs_freecounter_unavailable(mount, counter) ((uint64_t)ELSEWHERE)
#define xfs_rtbxlen_to_blen(mount, length) \
  ((void)(length), (xfs_rfsblock_t)ELSEWHERE)
#define xfs_qm_statvfs(inode, st) ((void)ELSEWHERE)
#undef XFS_FSB_TO_INO
#define XFS_FSB_TO_INO(mount, block) ((void)(block), (xfs_ino_t)ELSEWHERE)

#include "xfs_super.c"

STATFS_COPIES_NOTHING(xfs_fs_statfs)
