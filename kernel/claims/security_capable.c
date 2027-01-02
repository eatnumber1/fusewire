// SPDX-License-Identifier: GPL-2.0-only
/* What the kernel answers after it has asked each security module for a
 * capability: a claim for the prover of bedrock.
 */
#include <linux/capability.h>
#include <linux/jump_label.h>
#include <linux/lsm_hooks.h>
#include <linux/security.h>
#include <linux/static_call.h>
#include <linux/uaccess.h>

#include "caller_memory.h"

/* A place in the list of a hook that is off is as one whose function gives 0.
 */
#undef static_branch_unlikely
#define static_branch_unlikely(key) 1
/* The place by its name, not by way of a variable. */
#undef static_call
#define static_call(name) STATIC_CALL_TRAMP(name)

#include "security.c"

/* There is such a capability. Owed by who asks. capable.c proves it of
 * `capable`, `ns_capable`, `ns_capable_noaudit` and `ns_capable_setid`, which
 * refuse any other number. Each other function that asks still owes it.
 *
 * Each module's function is asked only so. Owed by each: then it writes nothing
 * to the caller's memory, and gives 0 or an error.
 */
#define OF_CAPABLE                                                        \
  const struct cred *cred, struct user_namespace *spaces, int capability, \
      unsigned int options
GIVES_ONLY(security_capable, (OF_CAPABLE), (OF_CAPABLE, int returned),
           cap_valid(capability))
COPIES_NOTHING(security_capable, (OF_CAPABLE),
               (cred, spaces, capability, options))
