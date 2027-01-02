// SPDX-License-Identifier: GPL-2.0-only
/* What the two functions that find a value in a leaf or in the inode answer:
 * claims for the prover of bedrock. xfs_attr_get asks them (xfs_attr_get.c).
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
#include "xfs_sb.h"
#include "xfs_mount.h"
#include "xfs_da_format.h"
#include "xfs_da_btree.h"
#include "xfs_inode.h"
#include "xfs_trans.h"
#include "xfs_bmap_btree.h"
#include "xfs_bmap.h"
#include "xfs_attr_sf.h"
#include "xfs_attr.h"
#include "xfs_attr_remote.h"
#include "xfs_attr_leaf.h"
#include "xfs_error.h"
#include "xfs_trace.h"
#include "xfs_buf_item.h"
#include "xfs_dir2.h"
#include "xfs_log.h"
#include "xfs_ag.h"
#include "xfs_errortag.h"
#include "xfs_health.h"
/* clang-format on */

#include "caller_memory.h"
#include "xattr_value.h"
#include "xfs_value.h"

/* What the rest of XFS does, which is given no memory of the caller's. Owed by
 * each: that it writes nothing there.
 */
#undef memcmp
#define memcmp(one, other, size) reads_name()
#define trace_xfs_attr_sf_lookup(args) ((void)ELSEWHERE)
#define xfs_attr3_rmt_blocks(mount, size) ((unsigned int)ELSEWHERE)
#undef kvmalloc
#define kvmalloc(size, flags) ((void)ELSEWHERE, any_memory())
/* It reads a value from the blocks that it has for itself. Owed by it: that it
 * writes only the `valuelen` bytes of the room.
 */
int reads_blocks(OF_LENGTHS);
int reads_blocks(OF_LENGTHS) { return 0; }
bool reads_blocks_first(OF_LENGTHS);
bool reads_blocks_first(OF_LENGTHS) {
  return (keeps_notes(times, note) & (args->valuelen == had) & (had >= 0) &
          (args->rmtvaluelen == had) & IS_NO_NOTE(args->value, (size_t)had)) &&
         bedrock_has_object(args->value, (size_t)had);
}
bool reads_blocks_then(OF_LENGTHS, int returned);
bool reads_blocks_then(OF_LENGTHS, int returned) {
  return keeps_notes(times, note) & (args->valuelen == had) &
         ((returned == 0) | IS_ERROR(returned));
}
#define xfs_attr_rmtval_get(args) reads_blocks(WITH_LENGTHS(args))
/* How long a value is of which the disk says that it isn't in the leaf: any
 * number. With is_below_2_31 it is what 6.18 rests on.
 */
unsigned int length_on_disk(void);
unsigned int length_on_disk(void) { return 0; }
bool is_below_2_31(unsigned int returned);
bool is_below_2_31(unsigned int returned) { return returned <= INT_MAX; }
#undef be32_to_cpu
#define be32_to_cpu(field)                                                   \
  __builtin_choose_expr(__builtin_strcmp(#field, "name_rmt->valuelen") == 0, \
                        length_on_disk(), __be32_to_cpu(field))

#include "xfs_attr_leaf.c"

OF_ARGS(xfs_inode_value, xfs_attr_shortform_getvalue(&asked))
/* Wrong: a 0 is written after the room, where a note may be. Its names are its
 * own, as is_at_entry finds those of the claim.
 */
static __always_inline int clears_one_more(struct xfs_da_args *args, char *room,
                                           size_t count) {
  int given = xfs_attr_shortform_getvalue(args);

  if (count) room[count] = 0;
  return given;
}
OF_LENGTH(xfs_inode_value_clears_one_more, clears_one_more(&asked, value, size),
          GIVES_LENGTH(answer, &asked, AS_INT(size), times, note))
/* When the next attribute in the inode is looked at. */
bool is_at_entry(const struct xfs_da_args *args, void *value, size_t size,
                 unsigned int times, unsigned long note);
bool is_at_entry(const struct xfs_da_args *args, void *value, size_t size,
                 unsigned int times, unsigned long note) {
  return keeps_notes(times, note) & keeps_args(args, value, size) &
         (args->rmtblkno == 0);
}
/* Any entry of a leaf, as it was found: one with its value there has no block.
 * Owed by xfs_attr3_leaf_lookup_int.
 */
static __always_inline int is_entry(struct xfs_attr_leafblock *from,
                                    const struct xfs_da_args *args) {
  return (args->rmtblkno == 0) |
         !(xfs_attr3_leaf_entryp(from)[args->index].flags & XFS_ATTR_LOCAL);
}
bool is_found(struct xfs_buf *leaf, const struct xfs_da_args *given,
              void *value, size_t size);
bool is_found(struct xfs_buf *leaf, const struct xfs_da_args *given,
              void *value, size_t size) {
  return (is_entry(leaf->b_addr, given) & (size <= INT_MAX)) &&
         HAS_ROOM(value, AS_INT(size));
}
/* 7.4 keeps this for any disk, and so does 6.18 from 6.18.61 on, as it refuses
 * a length of less than 0 or more than 65536, and a leaf with one. Upstream's
 * 0643549ffecaeb716c0b75590a9b76dfa5eb35b3 and
 * 15ccd92a782a0253f4a17895f3d3f71e5c1d1973 do that.
 * 6.18 takes a length of 2^31 or more for one of less than 0, which is less
 * than any room. Then it copies as many bytes as the disk says, and writes past
 * the room: no claim about such a disk and a room can hold.
 */
OF_ARGS(xfs_leaf_value, xfs_attr3_leaf_getvalue(leaf, &asked))
/* The same of a disk that has no value of 2^31 bytes or more. */
OF_LENGTH(xfs_leaf_value_gives_a_small_length,
          xfs_attr3_leaf_getvalue(leaf, &asked),
          GIVES_LENGTH(answer, &asked, AS_INT(size), times, note))
/* What 6.18 keeps for any disk: who asks for no bytes gets any length, also one
 * of less than 0, and nothing is written but that.
 */
bool is_asked_for_none(struct xfs_buf *leaf, const struct xfs_da_args *given,
                       void *value, size_t size);
bool is_asked_for_none(struct xfs_buf *leaf, const struct xfs_da_args *given,
                       void *value, size_t size) {
  return is_entry(leaf->b_addr, given) & (size == 0);
}
OF_LENGTH(xfs_leaf_value_writes_nothing, xfs_attr3_leaf_getvalue(leaf, &asked),
          keeps_notes(times, note) & (asked.value == value) &
              ((answer == 0) | IS_ERROR(answer)))
/* Wrong of 6.18: the length may be less than 0. */
OF_LENGTH(xfs_leaf_value_gives_no_less_than_0,
          xfs_attr3_leaf_getvalue(leaf, &asked), asked.valuelen >= 0)
/* When the next free range of a leaf is read. */
bool is_at_map(int i, struct xfs_attr_leafblock *from,
               const struct xfs_da_args *args, void *value, size_t size,
               unsigned int times, unsigned long note);
bool is_at_map(int i, struct xfs_attr_leafblock *from,
               const struct xfs_da_args *args, void *value, size_t size,
               unsigned int times, unsigned long note) {
  return keeps_notes(times, note) & keeps_args(args, value, size) &
         is_entry(from, args) & (i >= 0) & (i <= XFS_ATTR_LEAF_MAPSIZE);
}
