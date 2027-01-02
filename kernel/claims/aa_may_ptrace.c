// SPDX-License-Identifier: GPL-2.0-only
/* What AppArmor answers if a task asks to trace another: a claim for the prover
 * of bedrock.
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/ptrace.h>
#include <linux/uaccess.h>

#include "include/audit.h"
#include "include/capability.h"
#include "include/cred.h"
#include "include/ipc.h"
#include "include/label.h"
#include "include/policy.h"
#include "include/task.h"
/* After all headers of the kernel. */
#include "apparmor_profiles.h"

/* The claim of aa_capable.c, which has to be asked for a capability that there
 * is.
 */
int asks_profiles(int capability);
int asks_profiles(int capability) { return 0; }
GIVES_ONLY(asks_profiles, (int capability), (int capability, int returned),
           cap_valid(capability))
#define aa_capable(cred, label, capability, options) asks_profiles(capability)

#include "task.c"

/* While the profiles of who traces are asked, and then those of the other. */
bool tracer_gave(int __E);
bool tracer_gave(int __E) { return begins() & IS_ERROR_OR_0(__E); }
bool tracee_gave(int error, int __E6);
bool tracee_gave(int error, int __E6) {
  return begins() & IS_ERROR_OR_0(error) & IS_ERROR_OR_0(__E6);
}
COPIES_NOTHING(aa_may_ptrace,
               (const struct cred *tracer_cred, struct aa_label *tracer,
                const struct cred *tracee_cred, struct aa_label *tracee,
                u32 request),
               (tracer_cred, tracer, tracee_cred, tracee, request))
