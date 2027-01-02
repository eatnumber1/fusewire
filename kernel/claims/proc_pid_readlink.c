// SPDX-License-Identifier: GPL-2.0-only
/* What readlinkat writes to its caller's memory for a link of /proc to a file,
 * as /proc/self/fd/0 and /proc/self/exe: claims for the prover of bedrock.
 */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/uaccess.h>
#include <linux/proc_fs.h>
#include <linux/file.h>
#include <linux/namei.h>
#include <linux/mount.h>
#include <linux/dcache.h>
#include <linux/ptrace.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
/* clang-format on */

#include "caller_memory.h"

/* A function, as some of the source have a variable with the name of the notes.
 */
static __always_inline int goes_on(void) { return ELSEWHERE; }
/* The task is there or not, and may be looked at or not. */
struct task_struct *get_pid_task(struct pid *pid, enum pid_type type) {
  (void)ELSEWHERE;
  return any_memory();
}
#define put_task_struct(task) ((void)goes_on())
#define ptrace_may_access(task, mode) (goes_on() != 0)
#undef down_read_killable
#define down_read_killable(lock) any_error()
#undef up_read
#define up_read(lock) ((void)goes_on())
/* Owed by each link of /proc: it gives 0 or an error. */
#define proc_get_link(...) proc_get_link ? any_error() : 0
#define path_put(path) ((void)goes_on())
#undef kmalloc
#define kmalloc(size, flags) ((void)goes_on(), any_memory())
#undef kfree
#define kfree(memory) ((void)goes_on())
/* Owed by fs/d_path.c: an error, or a text that ends where the buffer does. */
#define d_path(path, buffer, size) gives_text(buffer, size)
static __always_inline char *gives_text(char *buffer, unsigned int size) {
  unsigned int start = ELSEWHERE;
  int error = any_error();

  return error ? ERR_PTR(error) : buffer + (start & (size - 1));
}

#include "base.c"

#define OF_LINK struct dentry *dentry, char __user *buffer, int count
bool has_room(OF_LINK);
bool has_room(OF_LINK) { return !copied.times & (count > 0); }
#define LINK proc_pid_readlink(dentry, buffer, count)
OF_ANSWER(readlink_of_a_file_sets_its_answer, LINK, (OF_LINK),
          SETS_ITS_ANSWER(answer, (unsigned long)buffer, (unsigned long)count))
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(readlink_of_a_file_sets_one_less, LINK, (OF_LINK),
          (answer <= 0) |
              IS_SET((unsigned long)buffer, (unsigned long)answer - 1))
OF_ANSWER(readlink_of_a_file_has_a_byte_left, LINK, (OF_LINK), answer < count)
/* This is wrong. */
LEAVES_A_BYTE(kmalloc_leaves_a_byte, kmalloc(1, GFP_KERNEL), false)
