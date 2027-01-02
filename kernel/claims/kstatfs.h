/* SPDX-License-Identifier: GPL-2.0-only */
/* That the statfs of a file system copies nothing to the caller of a system
 * call. fstatfs.c takes this for granted of each.
 */
#ifndef CLAIMS_KSTATFS_H
#define CLAIMS_KSTATFS_H

#include <linux/statfs.h>

#include "caller_memory.h"

/* The struct that is filled is none of the notes. */
bool is_no_note(struct kstatfs *st);
bool is_no_note(struct kstatfs *st) {
  return begins() &
         are_apart((unsigned long)st, sizeof(*st), &copied, sizeof(copied));
}

/* That `statfs` of a file system copies nothing, and gives 0 or an error. The
 * two claims after that are a little wrong, to see that the prover finds it.
 */
#define STATFS_COPIES_NOTHING(statfs)                                \
  OF_ANSWER(statfs##_copies_nothing, statfs(entry, st), (OF_STATFS), \
            !copied.times & ((answer == 0) | IS_ERROR(answer)))      \
  OF_ANSWER(statfs##_always_fails, statfs(entry, st), (OF_STATFS),   \
            !copied.times & IS_ERROR(answer))                        \
  bool statfs##_leaves_the_kind(OF_STATFS);                          \
  bool statfs##_leaves_the_kind(OF_STATFS) {                         \
    long kind = st->f_type;                                          \
                                                                     \
    statfs(entry, st);                                               \
    return !copied.times & (st->f_type == kind);                     \
  }
#define OF_STATFS struct dentry *entry, struct kstatfs *st
#endif
