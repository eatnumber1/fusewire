// SPDX-License-Identifier: GPL-2.0-only
/* What fstatfs writes to its caller's memory: claims for the prover of bedrock.
 */
#include <linux/compat.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/security.h>
#include <linux/statfs.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>

#include "caller_memory.h"

/* Owed by fs/file.c: an open file or none. */
unsigned long any_word(void);
unsigned long any_word(void) { return 0; }
struct fd fdget_raw(unsigned int fd) {
  (void)ELSEWHERE;
  return (struct fd){any_word()};
}
void fput(struct file *file) { (void)ELSEWHERE; }
#undef security_sb_statfs
#define security_sb_statfs(entry) any_error()
/* The handler of the file system is given a struct that is none of the notes.
 * Owed by each: it copies nothing, and gives 0 or an error.
 */
int fills(struct kstatfs *st, unsigned int times, unsigned long to,
          unsigned long size, unsigned long left, unsigned long note);
int fills(struct kstatfs *st, unsigned int times, unsigned long to,
          unsigned long size, unsigned long left, unsigned long note) {
  return 0;
}
bool fills_then(struct kstatfs *st, unsigned int times, unsigned long to,
                unsigned long size, unsigned long left, unsigned long note,
                int returned);
bool fills_then(struct kstatfs *st, unsigned int times, unsigned long to,
                unsigned long size, unsigned long left, unsigned long note,
                int returned) {
  return elsewhere_then(times, to, size, left, note, returned);
}
#define statfs(entry, st)                                                 \
  statfs == NULL ? 0                                                      \
                 : ((void)(entry),                                        \
                    (void)fills(st, copied.times, copied.to, copied.size, \
                                copied.left, copied.note),                \
                    any_error())

#include "statfs.c"
#undef statfs

/* The caller gives all of a variable. granted_of_a_whole_kstatfs shows that
 * is_no_note says no more of it.
 */
bool is_no_note(struct kstatfs *st);
bool is_no_note(struct kstatfs *st) {
  return begins() &
         are_apart((unsigned long)st, sizeof(*st), &copied, sizeof(copied));
}
#define IS_WHOLE bedrock_is_object(st, sizeof(*st))
bool is_whole_kstatfs(struct kstatfs *st);
bool is_whole_kstatfs(struct kstatfs *st) { return begins() && IS_WHOLE; }
bool granted_of_a_whole_kstatfs(struct kstatfs *st);
bool granted_of_a_whole_kstatfs(struct kstatfs *st) { return is_no_note(st); }

#define OF_FD int fd, struct kstatfs *st
GIVES_ONLY(fd_statfs, (OF_FD), (OF_FD, int returned), IS_WHOLE)
COPIES_NOTHING(fd_statfs, (OF_FD), (fd, st))
#define OF_PATH const struct path *path, struct kstatfs *st
bool vfs_statfs_then(const struct path *path, struct kstatfs *buf,
                     int returned);
bool vfs_statfs_then(const struct path *path, struct kstatfs *buf,
                     int returned) {
  return begins() & ((returned == 0) | IS_ERROR(returned));
}
bool vfs_statfs_first(struct kstatfs *buf);
bool vfs_statfs_first(struct kstatfs *buf) { return is_no_note(buf); }
COPIES_NOTHING(vfs_statfs, (OF_PATH), (path, st))
LEAVES_A_BYTE(fdget_of_fstatfs_leaves_a_byte, fdget_raw(0), false)
#define OF_FSTATFS unsigned int fd, struct statfs __user *buffer
#define FSTATFS __do_sys_fstatfs(fd, buffer)
#define SETS_BUFFER(count) SETS(answer, (unsigned long)buffer, count)
/* 120 is written out: it is what the C library's callers give. */
OF_ANSWER(fstatfs_sets_its_struct, FSTATFS, (OF_FSTATFS), SETS_BUFFER(120))
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(fstatfs_sets_one_byte_less, FSTATFS, (OF_FSTATFS), SETS_BUFFER(119))
OF_ANSWER(fstatfs_never_sets_it, FSTATFS, (OF_FSTATFS), answer != 0)
