// SPDX-License-Identifier: GPL-2.0-only
/* What the kernel answers after it has asked each security module whether
 * something is allowed: claims for the prover of bedrock.
 */
#include <linux/fs.h>
#include <linux/lsm_hooks.h>
#include <linux/security.h>
#include <linux/static_call.h>
#include <linux/uaccess.h>

#include "caller_memory.h"

/* Each place in the list of a hook asks a function of a module, or is off. Owed
 * by each such function: it writes nothing to the caller's memory, and gives 0
 * or an error. A place that is off is as one whose function gives 0.
 */
#undef static_branch_unlikely
#define static_branch_unlikely(key) 1
#define asks_a_module(...) any_error()
#undef static_call
#define static_call(name) asks_a_module

#include "security.c"

COPIES_NOTHING(security_capable,
               (const struct cred *cred, struct user_namespace *spaces,
                int capability, unsigned int options),
               (cred, spaces, capability, options))
COPIES_NOTHING(security_file_ioctl,
               (struct file * file, unsigned int command, unsigned long arg),
               (file, command, arg))
COPIES_NOTHING(security_file_permission, (struct file * file, int mask),
               (file, mask))
COPIES_NOTHING(security_inode_follow_link,
               (struct dentry * entry, struct inode *inode, bool rcu),
               (entry, inode, rcu))
COPIES_NOTHING(security_inode_get_acl,
               (struct mnt_idmap * idmap, struct dentry *entry,
                const char *name),
               (idmap, entry, name))
COPIES_NOTHING(security_inode_getattr, (const struct path *path), (path))
COPIES_NOTHING(security_inode_getxattr,
               (struct dentry * entry, const char *name), (entry, name))
/* 7.4, which has this header, tells the modules of the mount, too. */
#if __has_include("lsm.h")
#define OF_PERMISSION (idmap, inode, mask)
#else
#define OF_PERMISSION (inode, mask)
#endif
COPIES_NOTHING(security_inode_permission,
               (struct mnt_idmap * idmap, struct inode *inode, int mask),
               OF_PERMISSION)
COPIES_NOTHING(security_inode_readlink, (struct dentry * entry), (entry))
COPIES_NOTHING(security_ptrace_access_check,
               (struct task_struct * child, unsigned int mode), (child, mode))
COPIES_NOTHING(security_sb_statfs, (struct dentry * entry), (entry))
