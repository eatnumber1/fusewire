// SPDX-License-Identifier: GPL-2.0-only
/* What vfs_readlink writes to its caller's memory: claims for the prover of
 * bedrock. readlinkat(2) and readlink(2) give what it gives (statx.c).
 */
#include <asm/word-at-a-time.h>
#include <linux/audit.h>
#include <linux/bitops.h>
#include <linux/capability.h>
#include <linux/export.h>
#include <linux/fcntl.h>
#include <linux/file.h>
#include <linux/filelock.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/fsnotify.h>
#include <linux/hash.h>
#include <linux/init.h>
#include <linux/init_task.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/personality.h>
#include <linux/posix_acl.h>
#include <linux/sched/mm.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/wordpart.h>

#include "caller_memory.h"

const char *any_link(void);
const char *any_link(void) { return NULL; }
unsigned long any_length(void);
unsigned long any_length(void) { return 0; }
/* A file system's own functions. A call through a pointer calls one that is
 * there. An own readlink is noted: of it nothing is claimed.
 */
#define get_link(entry, inode, done) \
  get_link ? ((void)ELSEWHERE, any_link()) : NULL
#define readlink(entry, buffer, count) readlink ? own_readlink() : 0
static __always_inline int own_readlink(void) {
  copied.note = 1;
  return ELSEWHERE;
}
#undef strlen
#define strlen(text) any_length()
#undef do_delayed_call
#define do_delayed_call(call) ((void)(call), (void)ELSEWHERE)

#include "namei.c"

/* The inode of a file system is no note of this claim. */
#define OF_LINK struct dentry *dentry, char __user *buffer, int count
bool has_room(OF_LINK);
bool has_room(OF_LINK) {
  return begins() & (count > 0) &
         are_apart((unsigned long)dentry->d_inode, sizeof(struct inode),
                   &copied, sizeof(copied));
}
#define LINK vfs_readlink(dentry, buffer, count)
OF_ANSWER(readlink_sets_what_it_answers, LINK, (OF_LINK),
          (copied.note != 0) | SETS_ITS_ANSWER(answer, (unsigned long)buffer,
                                               (unsigned long)count))
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(readlink_sets_one_byte_less, LINK, (OF_LINK),
          (copied.note != 0) | (answer <= 0) |
              IS_SET((unsigned long)buffer, (unsigned long)answer - 1))
OF_ANSWER(readlink_answers_less_than_count, LINK, (OF_LINK),
          (copied.note != 0) | (answer < count))
