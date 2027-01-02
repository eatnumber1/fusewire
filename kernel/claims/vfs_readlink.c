// SPDX-License-Identifier: GPL-2.0-only
/* What vfs_readlink writes to its caller's memory: claims for the prover of
 * bedrock. readlinkat(2) and readlink(2) give what it gives (statx.c). They ask
 * for a byte or more, but XFS_IOC_READLINK_BY_HANDLE hands on any count.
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
 * there.
 */
#define get_link(entry, inode, done) \
  get_link ? ((void)ELSEWHERE, any_link()) : NULL
/* An own readlink sets what it answers, too. That is claimed of the links of
 * /proc (proc_pid_readlink.c and proc_ns_readlink.c), and is owed by each
 * other.
 */
#define readlink(entry, buffer, count) \
  readlink ? own_readlink(buffer, count) : 0
#define OF_OWN char __user *buffer, int count
int own_readlink(OF_OWN);
int own_readlink(OF_OWN) { return 0; }
bool own_readlink_first(OF_OWN);
bool own_readlink_first(OF_OWN) { return nothing_is_copied(); }
bool own_readlink_then(OF_OWN, int returned);
bool own_readlink_then(OF_OWN, int returned) {
  return SETS_ITS_ANSWER(returned, (unsigned long)buffer, (unsigned long)count);
}
#undef strlen
#define strlen(text) any_length()
#undef do_delayed_call
#define do_delayed_call(call) ((void)(call), (void)ELSEWHERE)

#include "namei.c"

/* The inode of a file system is no note of this claim. The count is any. */
#define OF_LINK struct dentry *dentry, char __user *buffer, int count
bool has_an_inode(OF_LINK);
bool has_an_inode(OF_LINK) {
  return nothing_is_copied() & are_apart((unsigned long)dentry->d_inode,
                                         sizeof(struct inode), &copied,
                                         sizeof(copied));
}
#define LINK vfs_readlink(dentry, buffer, count)
OF_ANSWER(readlink_sets_what_it_answers, LINK, (OF_LINK),
          SETS_ITS_ANSWER(answer, (unsigned long)buffer, (unsigned long)count))
/* Each a little wrong, to see that the prover finds it. The second leaves out a
 * count below 1, or an error alone would show that it is wrong.
 */
OF_ANSWER(readlink_sets_one_byte_less, LINK, (OF_LINK),
          (answer <= 0) |
              IS_SET((unsigned long)buffer, (unsigned long)answer - 1))
OF_ANSWER(readlink_answers_less_than_count, LINK, (OF_LINK),
          (answer < count) | (count <= 0))
/* The same of readlink_copy alone, which other links use, too. */
#define OF_COPY char __user *buffer, int count, const char *link, int length
#define COPY readlink_copy(buffer, count, link, length)
OF_ANSWER(readlink_copy_sets_its_answer, COPY, (OF_COPY),
          SETS_ITS_ANSWER(answer, (unsigned long)buffer, (unsigned long)count))
OF_ANSWER(readlink_copy_sets_one_byte_less, COPY, (OF_COPY),
          (answer <= 0) |
              IS_SET((unsigned long)buffer, (unsigned long)answer - 1))
OF_ANSWER(readlink_copy_has_a_byte_left, COPY, (OF_COPY),
          (answer < count) | (count <= 0))
