// SPDX-License-Identifier: GPL-2.0-only
/* Whether Smack's rules allow something: claims for the prover of bedrock. They
 * are about a kernel without CONFIG_SECURITY_SMACK_BRINGUP, as in
 * smack_hooks.c.
 */
#include <linux/audit.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/slab.h>

#include "smack.h"
/* After all headers of the kernel. */
#include "caller_memory.h"

#undef current_cred
#define current_cred() ((const struct cred *)any_memory())
#undef rcu_read_lock
#define rcu_read_lock() ((void)ELSEWHERE)
#undef rcu_read_unlock
#define rcu_read_unlock() ((void)ELSEWHERE)

#include "smack_access.c"

/* Owed by this function of smack_access.c: it writes nothing to the caller's
 * memory.
 */
#define OF_LOG                                                      \
  char *subject_label, char *object_label, int request, int result, \
      struct smk_audit_info *ad
bool smack_log_first(OF_LOG);
bool smack_log_first(OF_LOG) { return begins(); }
bool smack_log_then(OF_LOG);
bool smack_log_then(OF_LOG) { return begins(); }

/* Owed by this one, too, which asks commoncap.c: the same. */
bool smack_privileged_first(int cap);
bool smack_privileged_first(int cap) { return begins(); }
bool smack_privileged_then(int cap, bool returned);
bool smack_privileged_then(int cap, bool returned) { return begins(); }

#define OF_ACCESS                                                       \
  struct smack_known *subject, struct smack_known *object, int request, \
      struct smk_audit_info *a
GIVES_NO_MEMORY(smk_access, (OF_ACCESS), (OF_ACCESS, int returned))
COPIES_NOTHING(smk_access, (OF_ACCESS), (subject, object, request, a))
#define OF_TASK                                                    \
  struct task_smack *tsp, struct smack_known *obj_known, u32 mode, \
      struct smk_audit_info *a
GIVES_NO_MEMORY(smk_tskacc, (OF_TASK), (OF_TASK, int returned))
COPIES_NOTHING(smk_tskacc, (OF_TASK), (tsp, obj_known, mode, a))
COPIES_NOTHING(smk_curacc,
               (struct smack_known * object, u32 mode,
                struct smk_audit_info *a),
               (object, mode, a))
