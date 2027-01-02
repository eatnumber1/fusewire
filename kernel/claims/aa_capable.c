// SPDX-License-Identifier: GPL-2.0-only
/* What AppArmor answers if it is asked for a capability: a claim for the prover
 * of bedrock.
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/percpu.h>
#include <linux/security.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>

#include "include/apparmor.h"
#include "include/audit.h"
#include "include/capability.h"
#include "include/cred.h"
#include "include/label.h"
#include "include/policy.h"
/* After all headers of the kernel. */
#include "apparmor_profiles.h"

/* The cache of this processor, the one that there is here. Any time may be in
 * it, as others may change it.
 */
#undef get_cpu_var
#define get_cpu_var(name) (name)
#undef put_cpu_var
#define put_cpu_var(name) ((void)ELSEWHERE)
#define ktime_get_ns() ((u64)ELSEWHERE)
#define get_cred(of) ((const struct cred *)any_memory())
#define put_cred(of) ((void)ELSEWHERE)

#include "capability.c"

/* There is such a capability. Owed by who asks: apparmor_hooks.c and
 * aa_may_ptrace.c prove it of theirs.
 */
bool is_a_capability(int cap);
bool is_a_capability(int cap) { return begins() & cap_valid(cap); }
/* What one profile answers to it. It is told of in a variable that only who
 * asks knows, as aa_capable has one, with anything in it.
 */
#define OF_AUDIT_CAPS \
  struct apparmor_audit_data *ad, struct aa_profile *profile, int cap, int error
GIVES_ONLY(audit_caps, (OF_AUDIT_CAPS), (OF_AUDIT_CAPS, int returned),
           (cap_valid(cap) & IS_ERROR_OR_0(error)))
static __always_inline int audits_caps(const struct apparmor_audit_data *told,
                                       struct aa_profile *profile, int cap,
                                       int error) {
  struct apparmor_audit_data data = *told;

  return audit_caps(&data, profile, cap, error);
}
bool is_told_of_an_error(int cap, int error);
bool is_told_of_an_error(int cap, int error) {
  return begins() & cap_valid(cap) & IS_ERROR_OR_0(error);
}
COPIES_NOTHING(audits_caps,
               (const struct apparmor_audit_data *told,
                struct aa_profile *profile, int cap, int error),
               (told, profile, cap, error))
/* While the profiles are asked. */
bool profiles_gave(int __E);
bool profiles_gave(int __E) { return begins() & IS_ERROR_OR_0(__E); }
COPIES_NOTHING(aa_capable,
               (const struct cred *cred, struct aa_label *label, int cap,
                unsigned int options),
               (cred, label, cap, options))
