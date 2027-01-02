// SPDX-License-Identifier: GPL-2.0-only
/* What the name of a link of /proc to a namespace is made of: claims for the
 * prover of bedrock. proc_ns_readlink.c takes this for granted.
 */
#include <linux/exportfs.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/ipc_namespace.h>
#include <linux/ktime.h>
#include <linux/magic.h>
#include <linux/mnt_namespace.h>
#include <linux/mount.h>
#include <linux/nsfs.h>
#include <linux/nstree.h>
#include <linux/pid_namespace.h>
#include <linux/proc_fs.h>
#include <linux/proc_ns.h>
#include <linux/pseudo_fs.h>
#include <linux/seq_file.h>
#include <linux/time_namespace.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <linux/utsname.h>
#include <net/net_namespace.h>

#include "caller_memory.h"

/* Owed by lib/vsprintf.c: how long the text is, which may be any length. */
#define snprintf(text, size, ...) gives_length()
static __always_inline int gives_length(void) {
  int length = ELSEWHERE;

  return length < 0 ? 0 : length;
}
/* The two handlers of a kind of namespace: a namespace or none, and nothing. */
#define get(task) \
  get == NULL ? NULL : ((void)ELSEWHERE, (struct ns_common *)any_memory())
#define put(space) put == NULL ? (void)0 : (void)ELSEWHERE

#include "nsfs.c"
#undef get
#undef put

#define OF_NAME                                      \
  char *text, size_t size, struct task_struct *task, \
      const struct proc_ns_operations *operations
#define NAME ns_get_name(text, size, task, operations)
OF_ANSWER(namespace_has_a_name_or_none, NAME, (OF_NAME),
          !copied.times & ((answer == -ENOENT) | (answer >= 0)))
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(namespace_has_a_name, NAME, (OF_NAME), answer >= 0)
OF_ANSWER(namespace_has_no_name, NAME, (OF_NAME), answer == -ENOENT)
