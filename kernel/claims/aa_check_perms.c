// SPDX-License-Identifier: GPL-2.0-only
/* What AppArmor answers by the permissions that a profile gives: a claim for
 * the prover of bedrock.
 */
#include <linux/audit.h>
#include <linux/uaccess.h>

#include "include/apparmor.h"
#include "include/audit.h"
#include "include/lib.h"
#include "include/perms.h"
#include "include/policy.h"
/* After all headers of the kernel. */
#include "caller_memory.h"

/* Owed by AppArmor's audit.c: it writes nothing to the caller's memory. */
#define aa_audit_msg(...) ((void)ELSEWHERE)
/* 7.4 has this there, too. It gives any type. */
#define aa_select_audit_type(...) ((int)ELSEWHERE)

#include "lib.c"

/* The log is told of it in a variable that only who asks knows, or not. */
static __always_inline int checks_perms(const struct apparmor_audit_data *told,
                                        struct aa_profile *profile,
                                        const struct aa_perms *given,
                                        u32 request, bool is_told) {
  struct apparmor_audit_data data = *told;
  struct aa_perms perms = *given;

  return aa_check_perms(profile, &perms, request, is_told ? &data : NULL, NULL);
}
COPIES_NOTHING(checks_perms,
               (const struct apparmor_audit_data *told,
                struct aa_profile *profile, const struct aa_perms *given,
                u32 request, bool is_told),
               (told, profile, given, request, is_told))
