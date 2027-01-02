// SPDX-License-Identifier: GPL-2.0-only
/* What Smack answers where the kernel asks whether something is allowed: claims
 * for the prover of bedrock. They are about a kernel without
 * CONFIG_SECURITY_SMACK_BRINGUP. With it, Smack's answer may be a number above
 * 0, which smack_ptrace_access_check gives on.
 */
#include <linux/audit.h>
#include <linux/binfmts.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/io_uring/cmd.h>
#include <linux/lsm_hooks.h>
#include <linux/rcupdate.h>
#include <linux/security.h>
#include <linux/uaccess.h>
#include <linux/watch_queue.h>
#include <net/cipso_ipv4.h>
#include <net/ip.h>
#include <net/ipv6.h>

#include "smack.h"
/* After all headers of the kernel. */
#include "caller_memory.h"

/* Any task, which has any credentials. */
#undef current
#define current ((struct task_struct *)ELSEWHERE)
#undef rcu_read_lock
#define rcu_read_lock() ((void)ELSEWHERE)
#undef rcu_read_unlock
#define rcu_read_unlock() ((void)ELSEWHERE)
/* smack_allows.c shows each. */
#define smk_curacc(...) any_error()
#define smk_tskacc(...) any_error()
/* Owed by smack_access.c: it writes nothing to the caller's memory. */
#define smack_log(...) ((void)ELSEWHERE)
#define smack_privileged_cred(...) (ELSEWHERE != 0)

#include "smack_lsm.c"

/* Owed by this function of smack.h, which only reads: it writes nothing to the
 * caller's memory. It gives any label.
 */
bool smk_of_task_struct_obj_first(const struct task_struct *t);
bool smk_of_task_struct_obj_first(const struct task_struct *t) {
  return begins();
}
bool smk_of_task_struct_obj_then(const struct task_struct *t,
                                 struct smack_known *returned);
bool smk_of_task_struct_obj_then(const struct task_struct *t,
                                 struct smack_known *returned) {
  return begins();
}

/* 7.4, which has this header, tells of the mount, too. */
#if __has_include(<linux/folio_batch.h>)
#define OF_PERMISSION (idmap, inode, mask)
#else
#define OF_PERMISSION (inode, mask)
#endif
COPIES_NOTHING(smack_file_ioctl,
               (struct file * file, unsigned int command, unsigned long arg),
               (file, command, arg))
COPIES_NOTHING(smack_inode_get_acl,
               (struct mnt_idmap * idmap, struct dentry *entry,
                const char *name),
               (idmap, entry, name))
COPIES_NOTHING(smack_inode_getattr, (const struct path *path), (path))
COPIES_NOTHING(smack_inode_getxattr, (struct dentry * entry, const char *name),
               (entry, name))
COPIES_NOTHING(smack_inode_permission,
               (struct mnt_idmap * idmap, struct inode *inode, int mask),
               OF_PERMISSION)
COPIES_NOTHING(smack_ptrace_access_check,
               (struct task_struct * child, unsigned int mode), (child, mode))
COPIES_NOTHING(smack_sb_statfs, (struct dentry * entry), (entry))
