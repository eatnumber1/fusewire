// SPDX-License-Identifier: GPL-2.0-only
/* What the handler of XFS answers when it is asked for an extended attribute:
 * claims for the prover of bedrock. vfs_getxattr gives what it gives
 * (getxattr.c), and xfs_attr_get has claims of its own (xfs_attr_get.c).
 */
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
#include "xfs_da_format.h"
#include "xfs_trans_resv.h"
#include "xfs_mount.h"
#include "xfs_inode.h"
#include "xfs_da_btree.h"
#include "xfs_attr.h"
#include "xfs_acl.h"
#include "xfs_log.h"
#include "xfs_xattr.h"
#include "xfs_quota.h"
#include <linux/posix_acl_xattr.h>
/* clang-format on */

/* None of this copies anything to the caller. */
#define NOTES_ARE_ANY
#include "caller_memory.h"
#include "xattr_value.h"
#include "xfs_value.h"

#undef strlen
#define strlen(name) ((size_t)reads_name())
/* A bit that assembly reads. */
#define xfs_ifork_zapped(inode, fork) ((void)(inode), ELSEWHERE != 0)

/* What xfs_attr_get.c shows. The XFS of 6.18 before 6.18.61 keeps it only for a
 * disk that has no value of 2^31 bytes or more (xfs_attr_getvalue.c).
 */
#define xfs_attr_get(args) gives_length(WITH_LENGTHS(args))

#include "xfs_xattr.c"

/* It is the one handler of each prefix. */
#define OF_XFS                                                \
  const struct xattr_handler *handler, struct dentry *unused, \
      struct inode *inode, const char *name, void *room, size_t count
bool xfs_xattr_get_first(OF_XFS);
bool xfs_xattr_get_first(OF_XFS) {
  return (begins() & (count <= INT_MAX)) && HAS_ROOM(room, AS_INT(count));
}
OF_VALUE(xfs_xattr_get, AS_INT(count), (OF_XFS),
         (handler, unused, inode, name, room, count))
CLEARS_ONE_MORE(xfs_xattr_get, room, AS_INT(count), (OF_XFS),
                (handler, unused, inode, name, room, count))
