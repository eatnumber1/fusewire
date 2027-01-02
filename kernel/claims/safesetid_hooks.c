// SPDX-License-Identifier: GPL-2.0-only
/* What SafeSetID answers if a capability is asked for: a claim for the prover
 * of bedrock.
 */
#include <linux/cred.h>
#include <linux/lsm_hooks.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>
#include <linux/security.h>
#include <linux/uaccess.h>

/* After all headers of the kernel. */
#include "caller_memory.h"

/* Owed by kernel/printk: it writes nothing to the caller's memory. */
#undef printk
#define printk(...) ((void)ELSEWHERE)

#include "lsm.c"

/* Owed by this function of lsm.c, which looks for a rule: it writes nothing to
 * the caller's memory.
 */
#define OF_LOOKUP kid_t src, kid_t dst, enum setid_type new_type
bool setid_policy_lookup_first(OF_LOOKUP);
bool setid_policy_lookup_first(OF_LOOKUP) { return begins(); }
bool setid_policy_lookup_then(OF_LOOKUP, enum sid_policy_type returned);
bool setid_policy_lookup_then(OF_LOOKUP, enum sid_policy_type returned) {
  return begins();
}
COPIES_NOTHING(safesetid_security_capable,
               (const struct cred *cred, struct user_namespace *spaces,
                int capability, unsigned int options),
               (cred, spaces, capability, options))
