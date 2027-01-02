// SPDX-License-Identifier: GPL-2.0-only
/* What do_get_acl answers: a claim for the prover of bedrock. An access list is
 * an extended attribute, too, of which getxattr(2) asks it (getxattr.c).
 */
#include <linux/atomic.h>
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/filelock.h>
#include <linux/fs.h>
#include <linux/fsnotify.h>
#include <linux/iversion.h>
#include <linux/kernel.h>
#include <linux/mnt_idmapping.h>
#include <linux/namei.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <linux/sched.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/user_namespace.h>
#include <linux/xattr.h>

/* None of this copies anything to the caller. */
#define NOTES_ARE_ANY
#include "caller_memory.h"
#include "xattr_value.h"

#define posix_acl_type(name) reads_name()
#undef security_inode_get_acl
#define security_inode_get_acl(idmap, entry, name) any_error()
#define posix_acl_release(list) ((void)ELSEWHERE)
/* Any inode. */
#define d_inode(entry) ((struct inode *)any_memory())
/* Any user and group, or none. Owed by fs/mnt_idmapping.c and
 * kernel/user_namespace.c: they only read the maps.
 */
unsigned int any_id(void);
unsigned int any_id(void) { return 0; }
#undef current_user_ns
#define current_user_ns() NULL
#define make_vfsuid(idmap, spaces, user) ((vfsuid_t){any_id()})
#define make_vfsgid(idmap, spaces, group) ((vfsgid_t){any_id()})
#define from_kuid(spaces, user) ((uid_t)any_id())
#define from_kgid(spaces, group) ((gid_t)any_id())

#include "posix_acl.c"

/* Owed by __get_acl, and by what a file system gives it: nothing is copied. It
 * gives an error, none, or a list that is no part of the room for the value and
 * has fewer than 2^31 entries. Nobody changes a list that others can have.
 */
static __always_inline int is_list(const struct posix_acl *acl,
                                   const void *value, size_t size) {
  return (acl->a_count <= INT_MAX) &
         ((size == 0) |
          are_apart((unsigned long)value, size, acl, sizeof(*acl)));
}
bool has_list(struct mnt_idmap *idmap, struct dentry *dentry,
              struct inode *inode, int type, struct posix_acl *returned,
              void *kvalue, size_t size);
bool has_list(struct mnt_idmap *idmap, struct dentry *dentry,
              struct inode *inode, int type, struct posix_acl *returned,
              void *kvalue, size_t size) {
  return begins() &&
         (IS_ERR_OR_NULL(returned) || is_list(returned, kvalue, size));
}
/* When the next entry is written. */
bool is_at_entry(const struct posix_acl *acl, void *buffer, size_t size,
                 ssize_t real_size, ssize_t n, void *ext_entry);
bool is_at_entry(const struct posix_acl *acl, void *buffer, size_t size,
                 ssize_t real_size, ssize_t n, void *ext_entry) {
  return begins() & IS_NO_NOTE(buffer, size) & is_list(acl, buffer, size) &
         (real_size == 4 + 8 * (ssize_t)acl->a_count) & (n >= 0) &
         (n <= (ssize_t)acl->a_count) & ((size_t)real_size <= size) &
         ((unsigned long)ext_entry ==
          (unsigned long)buffer + 4 + 8 * (unsigned long)n);
}

/* The names are not those of do_get_acl, of which has_list has two. */
#define OF_LIST                                                      \
  struct mnt_idmap *map, struct dentry *entry, const char *acl_name, \
      void *value, size_t room
GIVES_VALUE(do_get_acl, value, room, (OF_LIST), (OF_LIST, ssize_t returned))
OF_VALUE(do_get_acl, room, (OF_LIST), (map, entry, acl_name, value, room))
CLEARS_ONE_MORE(do_get_acl, value, room, (OF_LIST),
                (map, entry, acl_name, value, room))
