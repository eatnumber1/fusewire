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
#include "statfs.c"

#define OF_FD int fd, struct kstatfs *st
GIVES_NO_MEMORY(fd_statfs, (OF_FD), (OF_FD, int returned))
#define OF_FSTATFS unsigned int fd, struct statfs __user *buffer
#define FSTATFS __do_sys_fstatfs(fd, buffer)
#define SETS_BUFFER(count) SETS(answer, (unsigned long)buffer, count)
/* 120 is written out: it is what the C library's callers give. */
OF_ANSWER(fstatfs_sets_its_struct, FSTATFS, (OF_FSTATFS), SETS_BUFFER(120))
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(fstatfs_sets_one_byte_less, FSTATFS, (OF_FSTATFS), SETS_BUFFER(119))
OF_ANSWER(fstatfs_never_sets_it, FSTATFS, (OF_FSTATFS), answer != 0)
