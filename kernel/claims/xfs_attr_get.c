// SPDX-License-Identifier: GPL-2.0-only
/* What xfs_attr_get answers: claims for the prover of bedrock. The handler asks
 * it (xfs_xattr_get.c), and it asks the functions of xfs_attr_leaf.c.
 */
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
#include "xfs_defer.h"
#include "xfs_da_format.h"
#include "xfs_da_btree.h"
#include "xfs_attr_sf.h"
#include "xfs_inode.h"
#include "xfs_trans.h"
#include "xfs_bmap.h"
#include "xfs_bmap_btree.h"
#include "xfs_attr.h"
#include "xfs_attr_leaf.h"
#include "xfs_attr_remote.h"
#include "xfs_quota.h"
#include "xfs_trans_space.h"
#include "xfs_trace.h"
#include "xfs_attr_item.h"
#include "xfs_xattr.h"
#include "xfs_parent.h"
/* clang-format on */

#include "caller_memory.h"
#include "xattr_value.h"
#include "xfs_value.h"

/* What the rest of XFS does, which is given no memory of the caller's. Owed by
 * each: that it writes nothing there.
 */
#undef XFS_STATS_INC
#define XFS_STATS_INC(mount, which) ((void)ELSEWHERE)
#define xfs_is_shutdown(mount) ((void)(mount), ELSEWHERE != 0)
#define xfs_assert_ilocked(inode, mode) ((void)ELSEWHERE)
#define xfs_ilock_attr_map_shared(inode) ((uint)ELSEWHERE)
#define xfs_iunlock(inode, mode) ((void)(mode), (void)ELSEWHERE)
#define xfs_iread_extents(trans, inode, fork) any_error()
#define xfs_iext_first(fork, place) ((void)ELSEWHERE)
#define xfs_iext_get_extent(fork, place, extent)     \
  ((extent)->br_startoff = (xfs_fileoff_t)ELSEWHERE, \
   (extent)->br_blockcount = (xfs_filblks_t)ELSEWHERE, true)
#define xfs_da_hashname(name, size) ((xfs_dahash_t)ELSEWHERE)
#define xfs_parent_hashattr(mount, name, size, value, count) \
  ((xfs_dahash_t)ELSEWHERE)
#define trace_xfs_attr_leaf_get(args) ((void)ELSEWHERE)
#define trace_xfs_attr_node_get(args) ((void)ELSEWHERE)
#define xfs_attr3_leaf_read(trans, inode, owner, block, buffer) \
  (*(buffer) = (struct xfs_buf *)any_memory(), any_error())
/* Which entry of a leaf has the name, and where the value is if it is not
 * there. Owed by it: that an entry with its value in the leaf comes with no
 * block. xfs_attr3_leaf_getvalue rests on that.
 */
#define FINDS(args)                                                      \
  ((args)->index = ELSEWHERE, (args)->rmtblkno = (xfs_dablk_t)ELSEWHERE, \
   (args)->rmtvaluelen = ELSEWHERE, (args)->rmtblkcnt = ELSEWHERE,       \
   any_error())
#define xfs_attr3_leaf_lookup_int(buffer, args) FINDS(args)
#define xfs_trans_brelse(trans, buffer) ((void)ELSEWHERE)
/* As that, in a tree. Here it sets none of the args: only
 * xfs_attr3_leaf_getvalue reads what it sets.
 */
#define xfs_da3_node_lookup_int(state, found) \
  (*(found) = any_error(), any_error())
#define xfs_da_state_free(state) ((void)ELSEWHERE)
/* The state of a search is an object of its own. Owed by mm/slub.c. */
struct xfs_da_state *any_state(void);
struct xfs_da_state *any_state(void) { return NULL; }
bool is_a_state(struct xfs_da_state *returned);
bool is_a_state(struct xfs_da_state *returned) {
  return IS_NO_NOTE(returned, sizeof(*returned));
}
bool is_whole_state(struct xfs_da_state *returned);
bool is_whole_state(struct xfs_da_state *returned) {
  return bedrock_is_object(returned, sizeof(*returned));
}
#define xfs_da_state_alloc(args) ((void)ELSEWHERE, any_state())
/* Owed by fs/xfs/libxfs/xfs_da_btree.c: a tree is no deeper than that, and a
 * search that finds a name has been in one block at least.
 */
#define active active % (XFS_DA_NODE_MAXDEPTH + 1)

/* What xfs_attr_getvalue.c shows. The XFS of 6.18 before 6.18.61 keeps the
 * second only for a disk that has no value of 2^31 bytes or more.
 */
#define xfs_attr_shortform_getvalue(args) gives_length(WITH_LENGTHS(args))
#define xfs_attr3_leaf_getvalue(buffer, args) \
  ((void)(buffer), gives_length_of_found(WITH_LENGTHS(args)))

#include "xfs_attr.c"
#undef active

OF_ARGS(xfs_attr_get, xfs_attr_get(&asked))
/* Wrong: who asks for no bytes may get a length that is more than `size`. */
OF_LENGTH(xfs_attr_get_gives_a_length_unasked,
          (asked.valuelen = 0, leaf ? xfs_attr_leaf_get(&asked)
                                    : xfs_attr_shortform_getvalue(&asked)),
          GIVES_LENGTH(answer, &asked, AS_INT(size), times, note))
/* When the next buffer of the way is given back: a 0 is written at its place in
 * the state, of which `i` is the number, and so to none of the notes.
 */
#define OF_WAY                                                             \
  const struct xfs_da_args *args, const struct xfs_da_state *state, int i, \
      int error, size_t size, unsigned int times, unsigned long note
bool has_length(OF_WAY);
bool has_length(OF_WAY) {
  return GIVES_LENGTH(error, args, AS_INT(size), times, note) & (i >= 0) &
         IS_NO_NOTE(state, sizeof(*state));
}
