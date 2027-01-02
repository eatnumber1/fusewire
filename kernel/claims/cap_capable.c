// SPDX-License-Identifier: GPL-2.0-only
/* What the capabilities, which each kernel has as a security module, answer
 * where the kernel asks whether something is allowed: claims for the prover of
 * bedrock.
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/lsm_hooks.h>
#include <linux/ptrace.h>
#include <linux/rcupdate.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <trace/events/capability.h>

/* After all headers of the kernel. */
#include "caller_memory.h"

/* Any credentials. */
#undef current_cred
#define current_cred() ((const struct cred *)ELSEWHERE)
#undef rcu_read_lock
#define rcu_read_lock() ((void)ELSEWHERE)
#undef rcu_read_unlock
#define rcu_read_unlock() ((void)ELSEWHERE)
/* Owed by kernel/capability.c, which asks each module: it writes nothing to the
 * caller's memory.
 */
#define ns_capable(spaces, capability) (ELSEWHERE != 0)
/* Owed by who listens to it: each writes nothing to the caller's memory. */
#undef trace_cap_capable
#define trace_cap_capable(...) ((void)ELSEWHERE)

#include "commoncap.c"

/* Owed by who asks: there is such a capability. */
bool is_a_capability(int capability);
bool is_a_capability(int capability) {
  return begins() & cap_valid(capability);
}
COPIES_NOTHING(cap_capable,
               (const struct cred *cred, struct user_namespace *spaces,
                int capability, unsigned int options),
               (cred, spaces, capability, options))
COPIES_NOTHING(cap_ptrace_access_check,
               (struct task_struct * child, unsigned int mode), (child, mode))
