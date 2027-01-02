// SPDX-License-Identifier: GPL-2.0-only
/* What XFS's ioctl writes to its caller's memory, for two commands. */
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
#include "xfs_rtalloc.h"
#include "xfs_iwalk.h"
#include "xfs_itable.h"
#include "xfs_error.h"
#include "xfs_da_format.h"
#include "xfs_da_btree.h"
#include "xfs_attr.h"
#include "xfs_bmap.h"
#include "xfs_bmap_util.h"
#include "xfs_fsops.h"
#include "xfs_discard.h"
#include "xfs_quota.h"
#include "xfs_trace.h"
#include "xfs_icache.h"
#include "xfs_trans.h"
#include "xfs_btree.h"
#include <linux/fsmap.h>
#include "xfs_fsmap.h"
#include "scrub/xfs_scrub.h"
#include "xfs_sb.h"
#include "xfs_ag.h"
#include "xfs_health.h"
#include "xfs_reflink.h"
#include "xfs_ioctl.h"
#include "xfs_xattr.h"
#include "xfs_rtbitmap.h"
#include "xfs_file.h"
#include "xfs_exchrange.h"
#include "xfs_handle.h"
#include "xfs_rtgroup.h"
#include <linux/mount.h>
#include <linux/fileattr.h>
/* clang-format on */

#include "caller_memory.h"

#undef trace_xfs_file_ioctl
#define trace_xfs_file_ioctl(inode) ((void)ELSEWHERE)
/* It fills the kernel's own copy of the label, not the caller's memory. */
#undef memtostr_pad
#define memtostr_pad(to, from) ((void)ELSEWHERE)

#include "xfs_ioctl.c"

/* The header of the kernel says `long`; each file system writes an int. */
OF_IOCTL(getversion_sets_an_int_xfs, xfs_file_ioctl, FS_IOC_GETVERSION,
         SETS(answer, arg, 4))
/* The label with a 0 after it, and not the 256 bytes of FSLABEL_MAX. */
OF_IOCTL(label_sets_13_xfs, xfs_file_ioctl, FS_IOC_GETFSLABEL,
         SETS(answer, arg, 13))
/* Each a little wrong, to see that the prover finds it. */
OF_IOCTL(getversion_sets_a_long_xfs, xfs_file_ioctl, FS_IOC_GETVERSION,
         SETS(answer, arg, 8))
OF_IOCTL(getversion_never_sets_it_xfs, xfs_file_ioctl, FS_IOC_GETVERSION,
         (answer != 0) & !copied.times)
OF_IOCTL(label_sets_12_xfs, xfs_file_ioctl, FS_IOC_GETFSLABEL,
         SETS(answer, arg, 12))
OF_IOCTL(label_never_sets_it_xfs, xfs_file_ioctl, FS_IOC_GETFSLABEL,
         (answer != 0) & !copied.times)
