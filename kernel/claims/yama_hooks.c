// SPDX-License-Identifier: GPL-2.0-only
/* What Yama answers if a task asks to trace another: a claim for the prover of
 * bedrock.
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/lsm_hooks.h>
#include <linux/ptrace.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/uaccess.h>

/* After all headers of the kernel. */
#include "caller_memory.h"

/* Any task. */
#undef current
#define current ((struct task_struct *)ELSEWHERE)
#undef rcu_read_lock
#define rcu_read_lock() ((void)ELSEWHERE)
#undef rcu_read_unlock
#define rcu_read_unlock() ((void)ELSEWHERE)
/* Owed by kernel/capability.c, which asks each module: it writes nothing to the
 * caller's memory.
 */
#define ns_capable(spaces, capability) (ELSEWHERE != 0)

#include "yama_lsm.c"

/* Owed by this function of yama_lsm.c, which writes to the log or has the task
 * do so later: it writes nothing to the caller's memory.
 */
#define OF_REPORT \
  const char *access, struct task_struct *target, struct task_struct *agent
bool report_access_first(OF_REPORT);
bool report_access_first(OF_REPORT) { return begins(); }
bool report_access_then(OF_REPORT);
bool report_access_then(OF_REPORT) { return begins(); }
COPIES_NOTHING(yama_ptrace_access_check,
               (struct task_struct * child, unsigned int mode), (child, mode))
