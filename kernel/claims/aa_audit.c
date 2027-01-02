// SPDX-License-Identifier: GPL-2.0-only
/* What AppArmor answers after it has told the log of a check: a claim for the
 * prover of bedrock.
 */
#include <linux/audit.h>
#include <linux/lsm_audit.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>

#include "include/apparmor.h"
#include "include/audit.h"
#include "include/policy.h"
/* After all headers of the kernel. */
#include "apparmor_profiles.h"

/* Owed by security/lsm_audit.c, and by what it calls of AppArmor: audit_pre and
 * who asks' own function, as audit_cb of capability.c and audit_ptrace_cb of
 * task.c. Each writes nothing to the caller's memory, and changes nothing of
 * what it is told of.
 */
#define common_lsm_audit(...) ((void)ELSEWHERE)
/* Owed by kernel/signal.c: it writes nothing to the caller's memory. */
#define send_sig_info(...) ((int)ELSEWHERE)
/* This is the function here. */
#undef aa_audit

#include "audit.c"

/* It is told of in a variable that only who asks knows. */
static __always_inline int audits_what(const struct apparmor_audit_data *told,
                                       struct aa_profile *profile, int type,
                                       int error) {
  struct apparmor_audit_data data = *told;

  data.error = error;
  return aa_audit(type, profile, &data, NULL);
}
bool is_told_of_an_error(int error);
bool is_told_of_an_error(int error) { return begins() & IS_ERROR_OR_0(error); }
COPIES_NOTHING(audits_what,
               (const struct apparmor_audit_data *told,
                struct aa_profile *profile, int type, int error),
               (told, profile, type, error))
