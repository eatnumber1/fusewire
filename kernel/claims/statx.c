// SPDX-License-Identifier: GPL-2.0-only
/* What statx, fstat, fstatat and readlinkat write to their caller's memory:
 * claims for the prover of bedrock.
 */
#include <asm/unistd.h>
#include <linux/blkdev.h>
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/highuid.h>
#include <linux/iversion.h>
#include <linux/mm.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/security.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <trace/events/timestamp.h>

#include "caller_memory.h"

/* Any user that a mount maps, or none. */
#undef current_user_ns
#define current_user_ns() NULL
#define from_kuid_munged(spaces, user) ((uid_t)ELSEWHERE)
#define from_kgid_munged(spaces, group) ((gid_t)ELSEWHERE)
#undef security_inode_readlink
#define security_inode_readlink(entry) any_error()
#undef touch_atime
#define touch_atime(path) ((void)ELSEWHERE)
NAMES_ARE_FOUND
/* Owed by fs/file.c: an open file or none, and by block/bdev.c and
 * fs/inode.c: they write nothing to the caller's memory.
 */
unsigned long any_word(void);
unsigned long any_word(void) { return 0; }
struct fd fdget_raw(unsigned int fd) {
  (void)ELSEWHERE;
  return (struct fd){any_word()};
}
void fput(struct file *file) { (void)ELSEWHERE; }
void bdev_statx(const struct path *path, struct kstat *stat, u32 request_mask) {
  (void)ELSEWHERE;
}
u64 inode_query_iversion(struct inode *inode) { return (u64)ELSEWHERE; }
#undef trace_fill_mg_cmtime
#define trace_fill_mg_cmtime(inode, changed, modified) ((void)ELSEWHERE)
#undef security_inode_getattr
#define security_inode_getattr(path) any_error()
/* Any inode, with any flags, on any mount. So the solver has no chain of
 * pointers to follow through what was written meanwhile.
 */
#define d_backing_inode(entry) ((struct inode *)any_memory())
#define mnt_idmap(mount) ((struct mnt_idmap *)any_memory())
#undef IS_AUTOMOUNT
#define IS_AUTOMOUNT(inode) (ELSEWHERE != 0)
#undef IS_DAX
#define IS_DAX(inode) (ELSEWHERE != 0)
/* A length is read again while it changes. */
#define i_size_read(inode) ((loff_t)ELSEWHERE)
/* It marks a time of the inode, which is none of the notes. */
#define atomic_fetch_or(bits, word) ELSEWHERE
/* The handler of the file system. That it is so is claimed of those of ext4,
 * XFS and btrfs, and is owed by each other.
 */
int is_given(struct kstat *stat, unsigned int times, unsigned long to,
             unsigned long size, unsigned long left, unsigned long note);
int is_given(struct kstat *stat, unsigned int times, unsigned long to,
             unsigned long size, unsigned long left, unsigned long note) {
  return 0;
}
bool is_given_then(struct kstat *stat, unsigned int times, unsigned long to,
                   unsigned long size, unsigned long left, unsigned long note,
                   int returned);
bool is_given_then(struct kstat *stat, unsigned int times, unsigned long to,
                   unsigned long size, unsigned long left, unsigned long note,
                   int returned) {
  return elsewhere_then(times, to, size, left, note, returned);
}
#define getattr(spaces, path, stat, request_mask, flags)                    \
  getattr == NULL ? 0                                                       \
                  : ((void)(flags),                                         \
                     (void)is_given(stat, copied.times, copied.to,          \
                                    copied.size, copied.left, copied.note), \
                     any_error())

#include "stat.c"
#undef getattr

#define OF_NAME                                                      \
  int dfd, struct filename *filename, int flags, struct kstat *stat, \
      u32 request_mask
GIVES_ONLY(vfs_statx, (OF_NAME), (OF_NAME, int returned), IS_ALL)
#define OF_FD int fd, int flags, struct kstat *stat, u32 request_mask
GIVES_ONLY(vfs_statx_fd, (OF_FD), (OF_FD, int returned), IS_ALL)
#define OF_FSTAT int fd, struct kstat *stat
GIVES_ONLY(vfs_fstat, (OF_FSTAT), (OF_FSTAT, int returned), IS_ALL)
#define OF_FSTATAT \
  int dfd, const char __user *filename, struct kstat *stat, int flags
GIVES_ONLY(vfs_fstatat, (OF_FSTATAT), (OF_FSTATAT, int returned), IS_ALL)

/* 256 and 144 are written out: they are what the C library's callers give. In
 * each case the two claims after the first are a little wrong, to see that the
 * prover finds it.
 */
#define OF_STATX                                                               \
  int dfd, const char __user *filename, unsigned int flags, unsigned int mask, \
      struct statx __user *buffer
#define STATX __do_sys_statx(dfd, filename, flags, mask, buffer)
#define SETS_BUFFER(count) SETS(answer, (unsigned long)buffer, count)
OF_ANSWER(statx_sets_its_struct, STATX, (OF_STATX), SETS_BUFFER(256))
OF_ANSWER(statx_sets_one_byte_less, STATX, (OF_STATX), SETS_BUFFER(255))
OF_ANSWER(statx_never_sets_it, STATX, (OF_STATX), answer != 0)

#define OF_STAT \
  int fd, const char __user *filename, struct stat __user *buffer, int flags
#define BY_NAME __do_sys_newfstatat(fd, filename, buffer, flags)
OF_ANSWER(fstatat_sets_its_struct, BY_NAME, (OF_STAT), SETS_BUFFER(144))
OF_ANSWER(fstatat_sets_one_byte_less, BY_NAME, (OF_STAT), SETS_BUFFER(143))
OF_ANSWER(fstatat_never_sets_it, BY_NAME, (OF_STAT), answer != 0)

/* The C library asks for a descriptor's file in one way or the other. */
#define OF_EITHER bool is_by_name, OF_STAT
#define BY_EITHER \
  (is_by_name ? BY_NAME : __do_sys_newfstat((unsigned int)fd, buffer))
OF_ANSWER(fstat_sets_its_struct, BY_EITHER, (OF_EITHER), SETS_BUFFER(144))
OF_ANSWER(fstat_sets_one_byte_less, BY_EITHER, (OF_EITHER), SETS_BUFFER(143))
OF_ANSWER(fstat_never_sets_it, BY_EITHER, (OF_EITHER), answer != 0)

/* What the claim readlink_sets_what_it_answers shows of vfs_readlink. */
#define OF_READLINK struct dentry *dentry, char __user *buffer, int buflen
int vfs_readlink(OF_READLINK) { return 0; }
bool has_copied_nothing(int size);
bool has_copied_nothing(int size) { return !copied.times & (size > 0); }
bool vfs_readlink_first(OF_READLINK);
bool vfs_readlink_first(OF_READLINK) { return has_copied_nothing(buflen); }
bool vfs_readlink_then(OF_READLINK, int returned);
bool vfs_readlink_then(OF_READLINK, int returned) {
  return SETS_ITS_ANSWER(returned, (unsigned long)buffer,
                         (unsigned long)buflen);
}
/* At the start of each try: an answer of ESTALE has copied nothing. */
bool tries_anew(int bufsiz);
bool tries_anew(int bufsiz) { return has_copied_nothing(bufsiz); }
#define OF_LINK int dfd, const char __user *path, char __user *buffer, int count
#define LINK __do_sys_readlinkat(dfd, path, buffer, count)
OF_ANSWER(readlinkat_sets_what_it_answers, LINK, (OF_LINK),
          SETS_ITS_ANSWER(answer, (unsigned long)buffer, (unsigned long)count))
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(readlinkat_sets_one_byte_less, LINK, (OF_LINK),
          (answer <= 0) |
              IS_SET((unsigned long)buffer, (unsigned long)answer - 1))
OF_ANSWER(readlinkat_answers_less_than_count, LINK, (OF_LINK),
          (answer < count) | (count <= 0))

/* What is taken for granted above of four functions of this file, each of which
 * takes it for granted of those that it calls.
 */
bool is_whole(struct kstat *stat);
bool is_whole(struct kstat *stat) { return begins() & IS_ALL; }
bool granted_of_a_whole_variable(struct kstat *stat);
bool granted_of_a_whole_variable(struct kstat *stat) {
  return !copied.times && IS_APART;
}
#define OF_PATH                                                  \
  const struct path *path, struct kstat *stat, u32 request_mask, \
      unsigned int query_flags
GIVES_NO_MEMORY(vfs_getattr, (OF_PATH), (OF_PATH, int returned))
COPIES_NOTHING(vfs_getattr, (OF_PATH), (path, stat, request_mask, query_flags))
/* The claim fills_copy_nothing shows this. */
bool has_filled(struct mnt_idmap *idmap, u32 request_mask, struct inode *inode,
                struct kstat *stat);
bool has_filled(struct mnt_idmap *idmap, u32 request_mask, struct inode *inode,
                struct kstat *stat) {
  return begins();
}
COPIES_NOTHING(vfs_statx, (OF_NAME), (dfd, filename, flags, stat, request_mask))
COPIES_NOTHING(vfs_statx_fd, (OF_FD), (fd, flags, stat, request_mask))
COPIES_NOTHING(vfs_fstat, (OF_FSTAT), (fd, stat))
COPIES_NOTHING(vfs_fstatat, (OF_FSTATAT), (dfd, filename, stat, flags))

/* And what the handlers of file systems take for granted of three others. */
#define OF_FILL                                                                \
  int which, struct mnt_idmap *idmap, struct inode *inode, struct kstat *stat, \
      u32 request_mask, unsigned int unit
static __always_inline void fills(OF_FILL) {
  if (which == 0) generic_fillattr(idmap, request_mask, inode, stat);
  if (which == 1) fill_mg_cmtime(stat, request_mask, inode);
  if (which == 2) generic_fill_statx_atomic_writes(stat, unit, unit, unit);
}
#define OF_FILLS(name, before, holds)                     \
  bool name(OF_FILL);                                     \
  bool name(OF_FILL) {                                    \
    before;                                               \
    fills(which, idmap, inode, stat, request_mask, unit); \
    return holds;                                         \
  }
OF_FILLS(fills_copy_nothing, , !copied.times)
/* Each a little wrong, to see that the prover finds it. */
OF_FILLS(fills_leave_the_mask, u32 mask = stat->result_mask,
         stat->result_mask == mask)
OF_FILLS(fills_leave_what_is_set, u64 set = stat->attributes,
         stat->attributes == set)
/* This is wrong: a file may have more bytes than 32 bits can count. */
bool no_file_has_3_tib(struct inode *inode);
bool no_file_has_3_tib(struct inode *inode) {
  return i_size_read(inode) != 3LL << 40;
}
/* These are wrong. */
LEAVES_A_BYTE(fdget_raw_leaves_a_byte, fdget_raw(0), false)
LEAVES_A_BYTE(copy_leaves_a_byte, copies(NULL, 1), false)
