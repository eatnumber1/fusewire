/* SPDX-License-Identifier: GPL-2.0-only */
/* What AppArmor's checks ask of its profiles, for the claims about each check.
 * After all headers of the kernel.
 */
#ifndef CLAIMS_APPARMOR_PROFILES_H
#define CLAIMS_APPARMOR_PROFILES_H

#include "caller_memory.h"

/* What is asked of a profile, of a label and of their rules gives anything. */
#undef aa_label_next_confined
#define aa_label_next_confined(label, first) ((int)ELSEWHERE)
#undef profile_unconfined
#define profile_unconfined(profile) (ELSEWHERE != 0)
#undef unconfined
#define unconfined(label) (ELSEWHERE != 0)
#undef label_mediates
#define label_mediates(label, class) (ELSEWHERE != 0)
#undef RULE_MEDIATES
#define RULE_MEDIATES(rules, class) ((aa_state_t)ELSEWHERE)
#define aa_dfa_next(rules, state, number) ((aa_state_t)ELSEWHERE)
/* Permissions are any, as what they are is only told to aa_check_perms. */
#undef aa_lookup_perms
#define aa_lookup_perms(rules, state) ((struct aa_perms *)any_memory())
#define aa_profile_match_label(profile, rules, peer, class, request, perms) \
  ((void)ELSEWHERE)
#define aa_apply_modes_to_perms(profile, perms) \
  ((void)((perms)->complain = (u32)ELSEWHERE))
/* What is told of a check, without its own address. Only who writes it into the
 * log reads that. To the prover it would be known to all others.
 */
#undef DEFINE_AUDIT_DATA
#define DEFINE_AUDIT_DATA(name, of, which, what) \
  struct apparmor_audit_data name = {            \
      .class = (which), .op = (what), .common.type = (of)}

/* The claims of aa_check_perms.c and aa_audit.c: each writes nothing to the
 * caller's memory, and gives 0 or an error; the second if it is told of 0 or an
 * error.
 */
#define aa_check_perms(...) any_error()
int audits(int error);
int audits(int error) { return error; }
GIVES_ONLY(audits, (int error), (int error, int returned),
           ((error == 0) | IS_ERROR(error)))
#define aa_audit(type, profile, data, writes) audits((data)->error)

/* The last answer of a profile so far that was not 0, or 0. */
#define IS_ERROR_OR_0(answer) (((answer) == 0) | IS_ERROR(answer))
#endif
