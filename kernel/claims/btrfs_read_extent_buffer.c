// SPDX-License-Identifier: GPL-2.0-only
/* That btrfs's read_extent_buffer writes only where it is told to: claims for
 * the prover of bedrock. btrfs_getxattr reads the value with it
 * (btrfs_getxattr.c).
 */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/bitops.h>
#include <linux/slab.h>
#include <linux/bio.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/page-flags.h>
#if __has_include(<linux/folio_batch.h>)
#include <linux/rmap.h>
#include <linux/folio_batch.h>
#else
#include <linux/pagevec.h>
#endif
#include <linux/sched/mm.h>
#include <linux/spinlock.h>
#include <linux/blkdev.h>
#include <linux/swap.h>
#include <linux/writeback.h>
#include <linux/prefetch.h>
#include <linux/fsverity.h>
#include <linux/lockdep.h>
#include "extent_io.h"
#include "extent-io-tree.h"
#include "extent_map.h"
#include "ctree.h"
#include "btrfs_inode.h"
#include "bio.h"
#include "locking.h"
#include "backref.h"
#include "disk-io.h"
#include "subpage.h"
#include "zoned.h"
#include "block-group.h"
#include "compression.h"
#include "fs.h"
#include "accessors.h"
#include "file-item.h"
#include "file.h"
#include "dev-replace.h"
#include "super.h"
#include "transaction.h"
/* clang-format on */

#include "caller_memory.h"
#include "xattr_value.h"

/* What it says of a range that is not in the buffer. Owed by
 * fs/btrfs/messages.c: that it writes nothing to the caller's memory.
 */
#undef btrfs_warn
#define btrfs_warn(info, ...) ((void)ELSEWHERE)
#undef DEBUG_WARN
#define DEBUG_WARN(...) ((void)ELSEWHERE)
/* A page of the buffer. Owed by who makes a buffer: it has as many folios as
 * its length needs.
 */
#undef folio_address
#define folio_address(folio) ((void)(folio), (char *)any_memory())
/* Where in its folio the range begins. Owed by who makes a buffer: the size of
 * its folios is that of one.
 */
size_t in_folio(const struct extent_buffer *eb);
size_t in_folio(const struct extent_buffer *eb) { return 0; }
bool is_in_folio(const struct extent_buffer *eb, size_t returned);
bool is_in_folio(const struct extent_buffer *eb, size_t returned) {
  return returned < eb->folio_size;
}
#define get_eb_offset_in_folio(eb, start) in_folio(eb)

#include "extent_io.c"

bool bedrock_has_object(const void *place, size_t size);
#define OF_READ                                                  \
  const struct extent_buffer *eb, char *to, unsigned long start, \
      unsigned long count
/* A buffer, and room for `count` bytes, which are no more than an item says
 * with 16 bits. Owed by who makes a buffer, as
 * alloc_extent_buffer: the size of its folios, and the shift of it.
 */
bool is_given_room(OF_READ);
bool is_given_room(OF_READ) {
  return ((count <= U16_MAX) & IS_NO_NOTE(to, count) &
          (eb->folio_size > 0) & (eb->folio_size <= INT_MAX) &
          (eb->folio_shift < 64)) &&
         bedrock_has_object(to, count);
}
/* The notes are as they were, which may be any. The first byte after the room
 * may be the first one of `times`, and the last before it the last one of
 * `note`. So this tells also of zeros that are written there.
 */
static __always_inline int keeps_notes(unsigned int times, unsigned long note) {
  return (copied.times == times) & (copied.note == note);
}
/* When a part of it is copied from the next folio. */
bool is_at_part(const char *dst, unsigned long len, size_t offset,
                int unit_size, const char *to, unsigned long count,
                unsigned int times, unsigned long note);
bool is_at_part(const char *dst, unsigned long len, size_t offset,
                int unit_size, const char *to, unsigned long count,
                unsigned int times, unsigned long note) {
  return keeps_notes(times, note) & (count <= U16_MAX) & (len <= count) &
         ((unsigned long)dst == (unsigned long)to + (count - len)) &
         (unit_size > 0) & (offset < (size_t)unit_size);
}
#define OF_WRITES(name, before, from, size, holds) \
  bool name(OF_READ);                              \
  bool name(OF_READ) {                             \
    unsigned int times = copied.times;             \
    unsigned long note = copied.note;              \
    before;                                        \
    read_extent_buffer(eb, to, from, size);        \
    return keeps_notes(times, note) && (holds);    \
  }
/* A byte that is written outside of the room may be one of a note. */
OF_WRITES(read_extent_buffer_stays_within, , start, count, true)
/* Each a little wrong, to see that the prover finds it. This one asks for a
 * byte more than there is room for, if any is, of what is in no buffer, so for
 * zeros.
 */
OF_WRITES(read_extent_buffer_clears_one_more, , ULONG_MAX, count + (count != 0),
          true)
OF_WRITES(read_extent_buffer_leaves_the_last,
          char last = count ? to[count - 1] : 0, start, count,
          (count == 0) || to[count - 1] == last)
