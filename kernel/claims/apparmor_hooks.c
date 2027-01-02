// SPDX-License-Identifier: GPL-2.0-only
/* What AppArmor answers where the kernel asks whether something is allowed:
 * claims for the prover of bedrock.
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/lsm_hooks.h>
#include <linux/mnt_idmapping.h>
#include <linux/security.h>
#include <linux/uaccess.h>

#include "include/apparmor.h"
#include "include/capability.h"
#include "include/cred.h"
#include "include/file.h"
#include "include/ipc.h"
#include "include/label.h"
#include "include/path.h"
#include "include/policy.h"
/* After all headers of the kernel. */
#include "caller_memory.h"

/* Any credentials and any label. Who gets or puts them may sleep. */
#undef current_cred
#define current_cred() ((const struct cred *)any_memory())
#define get_task_cred(task) ((const struct cred *)any_memory())
#define put_cred(cred) ((void)ELSEWHERE)
#define cred_label(cred) ((struct aa_label *)any_memory())
#define aa_get_newest_cred_label(cred) ((struct aa_label *)any_memory())
#define aa_put_label(label) ((void)ELSEWHERE)
/* Not functions, which would be given the address of a variable: to the prover
 * any other function may change that variable then.
 */
#define __begin_current_label_crit_section(needs_put) \
  (*(needs_put) = ELSEWHERE != 0, (struct aa_label *)any_memory())
#define __end_current_label_crit_section(label, needs_put) ((void)ELSEWHERE)
/* It has a parameter in 7.4 alone. */
#define begin_current_label_crit_section(...)                       \
  (__VA_OPT__(*(__VA_ARGS__) = ELSEWHERE != 0, )(struct aa_label *) \
       any_memory())
#define end_current_label_crit_section(...) ((void)ELSEWHERE)
#undef unconfined
#define unconfined(label) (ELSEWHERE != 0)
#undef path_mediated_fs
#define path_mediated_fs(entry) (ELSEWHERE != 0)
/* Owed by AppArmor's file.c and task.c: each writes nothing to
 * the caller's memory, and gives 0 or an error.
 */
#define aa_file_perm(...) any_error()
#define aa_may_ptrace(...) any_error()
#define aa_path_perm(...) any_error()
/* The claim of aa_capable.c, which has to be asked for a capability that there
 * is.
 */
int asks_profiles(int capability);
int asks_profiles(int capability) { return 0; }
GIVES_ONLY(asks_profiles, (int capability), (int capability, int returned),
           cap_valid(capability))
#define aa_capable(cred, label, capability, options) asks_profiles(capability)

#include "lsm.c"

/* Owed by who asks: security_capable.c proves that it asks only for a
 * capability that there is, if it is asked so.
 */
bool is_a_capability(int capability);
bool is_a_capability(int capability) {
  return begins() & cap_valid(capability);
}
COPIES_NOTHING(apparmor_capable,
               (const struct cred *cred, struct user_namespace *spaces,
                int capability, unsigned int options),
               (cred, spaces, capability, options))
COPIES_NOTHING(apparmor_file_permission, (struct file * file, int mask),
               (file, mask))
COPIES_NOTHING(apparmor_inode_getattr, (const struct path *path), (path))
COPIES_NOTHING(apparmor_ptrace_access_check,
               (struct task_struct * child, unsigned int mode), (child, mode))
