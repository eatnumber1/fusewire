// SPDX-License-Identifier: GPL-2.0-only
/* What statx, fstat and fstatat write to their caller's memory: claims for the
 * prover of bedrock.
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
NAMES_ARE_FOUND

#include "stat.c"

#define OF_NAME                                                      \
  int dfd, struct filename *filename, int flags, struct kstat *stat, \
      u32 request_mask
GIVES_NO_MEMORY(vfs_statx, (OF_NAME), (OF_NAME, int returned))
#define OF_FD int fd, int flags, struct kstat *stat, u32 request_mask
GIVES_NO_MEMORY(vfs_statx_fd, (OF_FD), (OF_FD, int returned))
#define OF_FSTAT int fd, struct kstat *stat
GIVES_NO_MEMORY(vfs_fstat, (OF_FSTAT), (OF_FSTAT, int returned))
#define OF_FSTATAT \
  int dfd, const char __user *filename, struct kstat *stat, int flags
GIVES_NO_MEMORY(vfs_fstatat, (OF_FSTATAT), (OF_FSTATAT, int returned))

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
