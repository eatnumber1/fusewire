// SPDX-License-Identifier: GPL-2.0-only
/* What AppArmor answers if it is asked for a path or an open file: claims for
 * the prover of bedrock.
 */
#include <linux/cred.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mount.h>
#include <linux/tty.h>
#include <linux/uaccess.h>

#include "include/af_unix.h"
#include "include/apparmor.h"
#include "include/audit.h"
#include "include/cred.h"
#include "include/file.h"
#include "include/label.h"
#include "include/match.h"
#include "include/net.h"
#include "include/path.h"
#include "include/policy.h"
/* After all headers of the kernel. */
#include "apparmor_profiles.h"

/* What the rules of a profile say of a name is anything. */
#undef RULE_MEDIATES_v9NET
#define RULE_MEDIATES_v9NET(rules) ((aa_state_t)ELSEWHERE)
#undef RULE_MEDIATES_UNIX
#define RULE_MEDIATES_UNIX(rules) ((aa_state_t)ELSEWHERE)
#define aa_dfa_match(rules, state, name) ((aa_state_t)ELSEWHERE)
#undef current_fsuid
#define current_fsuid() KUIDT_INIT((uid_t)ELSEWHERE)
/* Owed by AppArmor's lsm.c: a buffer of its own, or none. */
#define aa_get_buffer(in_atomic) ((void)ELSEWHERE, (char *)any_memory())
#define aa_put_buffer(buffer) ((void)ELSEWHERE)
/* Owed by AppArmor's path.c: it writes into that buffer, and nothing to the
 * caller's memory, and gives 0 or an error.
 */
#define aa_path_name(path, flags, buffer, name, info, disconnected) \
  (*(name) = any_memory(), *(info) = any_memory(), any_error())

/* What AppArmor knows of a file is in memory of AppArmor's own, and never the
 * notes of a claim. ELSEWHERE may change it, as other threads may.
 */
struct aa_file_ctx its_context;
#undef file_ctx
#define file_ctx(file) (&its_context)
/* A store. That what is stored before it is seen before it concerns only other
 * threads.
 */
#undef rcu_assign_pointer
#define rcu_assign_pointer(to, label) ((void)((to) = (label)))
#undef rcu_read_lock
#define rcu_read_lock() ((void)ELSEWHERE)
#undef rcu_read_unlock
#define rcu_read_unlock() ((void)ELSEWHERE)
/* What labels are and whether one has another is anything. */
#undef path_mediated_fs
#define path_mediated_fs(entry) (ELSEWHERE != 0)
#undef __aa_subj_label_is_cached
#define __aa_subj_label_is_cached(subject, object) (ELSEWHERE != 0)
#define aa_label_is_subset(set, part) (ELSEWHERE != 0)
#define aa_label_merge(one, other, flags) ((struct aa_label *)any_memory())
#undef aa_get_newest_label
#define aa_get_newest_label(label) ((struct aa_label *)any_memory())
#undef aa_put_label
#define aa_put_label(label) ((void)ELSEWHERE)
#define __aa_label_next_not_in_set(place, set, part) \
  ((void)ELSEWHERE, (struct aa_profile *)any_memory())
/* Owed by AppArmor's net.c: it writes nothing to the caller's memory, and gives
 * 0 or an error.
 */
#define aa_sock_file_perm(...) any_error()

#include "file.c"

/* The log is told of it. Who asks has the permissions in a variable. */
#define OF_AUDIT_FILE                                                \
  const struct cred *subj_cred, struct aa_profile *profile,          \
      const struct aa_perms *perms, const char *op, u32 request,     \
      const char *name, const char *target, struct aa_label *tlabel, \
      kuid_t ouid, const char *info, int error
GIVES_ONLY(aa_audit_file, (OF_AUDIT_FILE), (OF_AUDIT_FILE, int returned),
           IS_ERROR_OR_0(error))
static __always_inline int audits_file(OF_AUDIT_FILE) {
  struct aa_perms given = *perms;

  return aa_audit_file(subj_cred, profile, &given, op, request, name, target,
                       tlabel, ouid, info, error);
}
COPIES_NOTHING(audits_file, (OF_AUDIT_FILE),
               (subj_cred, profile, perms, op, request, name, target, tlabel,
                ouid, info, error))

/* The path gets its name. */
#define OF_PATH_NAME                                                       \
  const char *op, const struct cred *subj_cred, struct aa_label *label,    \
      const struct path *path, int flags, char *buffer, const char **name, \
      struct path_cond *cond, u32 request
GIVES_NO_MEMORY(path_name, (OF_PATH_NAME), (OF_PATH_NAME, int returned))
/* While the log is told for each profile that it has none. */
bool has_no_name(int error);
bool has_no_name(int error) { return begins() & IS_ERROR(error); }
static __always_inline int names_path(const char *op,
                                      const struct cred *subj_cred,
                                      struct aa_label *label,
                                      const struct path *path, int flags,
                                      char *buffer, struct path_cond *cond,
                                      u32 request) {
  const char *name = NULL;

  return path_name(op, subj_cred, label, path, flags, buffer, &name, cond,
                   request);
}
COPIES_NOTHING(names_path,
               (const char *op, const struct cred *subj_cred,
                struct aa_label *label, const struct path *path, int flags,
                char *buffer, struct path_cond *cond, u32 request),
               (op, subj_cred, label, path, flags, buffer, cond, request))

/* One profile is asked. The one before may have left any permissions. */
#define OF_PROFILE                                                          \
  const char *op, const struct cred *subj_cred, struct aa_profile *profile, \
      const struct path *path, char *buffer, u32 request,                   \
      struct path_cond *cond, int flags, struct aa_perms *perms
GIVES_NO_MEMORY(profile_path_perm, (OF_PROFILE), (OF_PROFILE, int returned))
static __always_inline int asks_profile(OF_PROFILE) {
  struct aa_perms left = *perms;

  return profile_path_perm(op, subj_cred, profile, path, buffer, request, cond,
                           flags, &left);
}
COPIES_NOTHING(asks_profile, (OF_PROFILE),
               (op, subj_cred, profile, path, buffer, request, cond, flags,
                perms))

/* While the profiles are asked. */
bool profiles_gave(int __E);
bool profiles_gave(int __E) { return begins() & IS_ERROR_OR_0(__E); }
COPIES_NOTHING(aa_path_perm,
               (const char *op, const struct cred *subj_cred,
                struct aa_label *label, const struct path *path, int flags,
                u32 request, struct path_cond *cond),
               (op, subj_cred, label, path, flags, request, cond))

/* An open file is asked for by its path. */
#define OF_FILE_PATH                                                       \
  const char *op, const struct cred *subj_cred, struct aa_label *label,    \
      struct aa_label *flabel, struct file *file, u32 request, u32 denied, \
      bool in_atomic
GIVES_NO_MEMORY(__file_path_perm, (OF_FILE_PATH), (OF_FILE_PATH, int returned))
/* While the profiles of the task are asked, and then those of the file: all, or
 * those that the task has not.
 */
bool each_gave(int __E32);
bool each_gave(int __E32) { return begins() & IS_ERROR_OR_0(__E32); }
bool others_gave(int __E50);
bool others_gave(int __E50) { return begins() & IS_ERROR_OR_0(__E50); }
COPIES_NOTHING(__file_path_perm, (OF_FILE_PATH),
               (op, subj_cred, label, flabel, file, request, denied, in_atomic))
COPIES_NOTHING(aa_file_perm,
               (const char *op, const struct cred *subj_cred,
                struct aa_label *label, struct file *file, u32 request,
                bool in_atomic),
               (op, subj_cred, label, file, request, in_atomic))
