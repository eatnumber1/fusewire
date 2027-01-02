// SPDX-License-Identifier: GPL-2.0-only
/* What SELinux answers where the kernel asks whether something is allowed:
 * claims for the prover of bedrock.
 */
#include <linux/audit.h>
#include <linux/bpf.h>
#include <linux/bug.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/lsm_hooks.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>
#include <linux/security.h>
#include <linux/uaccess.h>

#include "avc.h"
#include "objsec.h"
/* After all headers of the kernel. */
#include "caller_memory.h"

/* Any credentials, and any number for who asks. */
#undef current_cred
#define current_cred() ((const struct cred *)any_memory())
/* Any number, which is only read, so that nobody else has a turn. */
#define ANY_NUMBER ((unsigned long)any_memory())
#define current_sid() ((u32)ANY_NUMBER)
#undef selinux_initialized
#define selinux_initialized() (ANY_NUMBER != 0)
#undef selinux_policycap_ioctl_skip_cloexec
#define selinux_policycap_ioctl_skip_cloexec() (ANY_NUMBER != 0)
/* The label of the inode that is asked for, in memory of its own, and never the
 * notes of a claim. Owed by selinux_inode_alloc_security and who makes an
 * inode: each has one.
 */
struct inode_security_struct its_label;
#define selinux_inode(inode) (&its_label)
#undef rcu_read_lock
#define rcu_read_lock() ((void)ELSEWHERE)
#undef rcu_read_unlock
#define rcu_read_unlock() ((void)ELSEWHERE)
/* Who waits lets others run. What it is called for, inode_doinit_with_dentry,
 * may change any memory here, so that others have their turn there.
 */
#undef might_sleep
#define might_sleep() ((void)0)
/* Owed by kernel/printk: it writes nothing to the caller's memory. */
#undef printk
#define printk(...) ((void)ELSEWHERE)
/* Nothing runs after it. Here the function goes on, so that a claim about each
 * answer is also about this. 6.18 has it for what is no capability.
 */
#undef BUG
#define BUG() ((void)ELSEWHERE)
/* Owed by SELinux's avc.c and avc.h: each writes nothing to the caller's
 * memory, and but for the number of the policy gives 0 or an error. The second
 * decides anything, and writes that where it is told to.
 */
#define avc_has_perm(...) any_error()
#define avc_has_perm_noaudit(asks, asked, class, wanted, flag, decision) \
  (*(decision) = (struct av_decision){.allowed = (u32)ELSEWHERE,         \
                                      .auditallow = (u32)ELSEWHERE,      \
                                      .auditdeny = (u32)ELSEWHERE,       \
                                      .seqno = (u32)ELSEWHERE,           \
                                      .flags = (u32)ELSEWHERE},          \
   any_error())
#define avc_has_extended_perms(...) any_error()
#define avc_audit(...) any_error()
#define avc_policy_seqno() ((u32)ANY_NUMBER)

#include "hooks.c"

/* Owed by this function of hooks.c, which reads the label of an inode anew: it
 * writes nothing to the caller's memory. Nobody reads what it returns.
 */
#define OF_LABEL struct inode *inode, struct dentry *opt_dentry
bool inode_doinit_with_dentry_first(OF_LABEL);
bool inode_doinit_with_dentry_first(OF_LABEL) { return begins(); }
bool inode_doinit_with_dentry_then(OF_LABEL, int returned);
bool inode_doinit_with_dentry_then(OF_LABEL, int returned) { return begins(); }

/* 7.4, which has this header, tells of all of a command. */
#if __has_include("initcalls.h")
#define OF_COMMAND unsigned int cmd
#else
#define OF_COMMAND u16 cmd
#endif
/* What the hooks of an open file ask. */
#define OF_FILE const struct cred *cred, struct file *file, u32 av
GIVES_NO_MEMORY(file_has_perm, (OF_FILE), (OF_FILE, int returned))
COPIES_NOTHING(file_has_perm, (OF_FILE), (cred, file, av))
#define OF_IOCTL_PERM \
  const struct cred *cred, struct file *file, u32 requested, OF_COMMAND
GIVES_NO_MEMORY(ioctl_has_perm, (OF_IOCTL_PERM), (OF_IOCTL_PERM, int returned))
COPIES_NOTHING(ioctl_has_perm, (OF_IOCTL_PERM), (cred, file, requested, cmd))

COPIES_NOTHING(selinux_capable,
               (const struct cred *cred, struct user_namespace *spaces,
                int capability, unsigned int options),
               (cred, spaces, capability, options))
COPIES_NOTHING(selinux_file_ioctl,
               (struct file * file, unsigned int command, unsigned long arg),
               (file, command, arg))
COPIES_NOTHING(selinux_file_permission, (struct file * file, int mask),
               (file, mask))
COPIES_NOTHING(selinux_ptrace_access_check,
               (struct task_struct * child, unsigned int mode), (child, mode))
COPIES_NOTHING(selinux_sb_statfs, (struct dentry * entry), (entry))
