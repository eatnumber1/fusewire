// SPDX-License-Identifier: GPL-2.0-only
/* What readlinkat writes to its caller's memory for a link of /proc to a
 * namespace, as /proc/self/ns/mnt: claims for the prover of bedrock.
 */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/proc_fs.h>
#include <linux/nsproxy.h>
#include <linux/ptrace.h>
#include <linux/namei.h>
#include <linux/file.h>
#include <linux/proc_ns.h>
#include <linux/sched/task.h>
#include <linux/uaccess.h>
/* clang-format on */

#include "caller_memory.h"

/* The task is there or not, and may be looked at or not. */
struct task_struct *get_pid_task(struct pid *pid, enum pid_type type) {
  (void)ELSEWHERE;
  return any_memory();
}
#define put_task_struct(task) ((void)ELSEWHERE)
#define ptrace_may_access(task, mode) (ELSEWHERE != 0)
#undef down_read_killable
#define down_read_killable(lock) any_error()
#undef up_read
#define up_read(lock) ((void)ELSEWHERE)
/* An error, or how long the name is, which may be any length. Its own claim is
 * in ns_get_name.c.
 */
#define ns_get_name(name, size, task, operations) gives_length()
static __always_inline int gives_length(void) {
  int length = ELSEWHERE;

  return length >= -MAX_ERRNO ? length : 0;
}
#undef strlen
#define strlen(text) ((unsigned long)ELSEWHERE)
/* Its own claim is in vfs_readlink.c. */
#define readlink_copy(buffer, count, link, length) copies_link(buffer, count)
int copies_link(char __user *buffer, int count);
int copies_link(char __user *buffer, int count) { return 0; }

#include "namespaces.c"

#define OF_COPY char __user *buffer, int count
bool copies_link_first(OF_COPY);
bool copies_link_first(OF_COPY) { return !copied.times & (count > 0); }
bool copies_link_then(OF_COPY, int returned);
bool copies_link_then(OF_COPY, int returned) {
  return SETS_ITS_ANSWER(returned, (unsigned long)buffer, (unsigned long)count);
}

#define OF_LINK struct dentry *dentry, char __user *buffer, int count
bool has_room(OF_LINK);
bool has_room(OF_LINK) { return !copied.times & (count > 0); }
#define LINK proc_ns_readlink(dentry, buffer, count)
OF_ANSWER(readlink_of_namespace_sets_answer, LINK, (OF_LINK),
          SETS_ITS_ANSWER(answer, (unsigned long)buffer, (unsigned long)count))
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(readlink_of_namespace_sets_one_less, LINK, (OF_LINK),
          (answer <= 0) |
              IS_SET((unsigned long)buffer, (unsigned long)answer - 1))
OF_ANSWER(readlink_of_namespace_has_byte_left, LINK, (OF_LINK), answer < count)
