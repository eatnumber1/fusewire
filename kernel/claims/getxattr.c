// SPDX-License-Identifier: GPL-2.0-only
/* What getxattr and fgetxattr write to their caller's memory: claims for the
 * prover of bedrock.
 */
#include <linux/audit.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/filelock.h>
#include <linux/fs.h>
#include <linux/fsnotify.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/posix_acl_xattr.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/xattr.h>

#include "caller_memory.h"
#include "xattr_value.h"

/* Owed by mm/slub.c, which gives no memory, or this: a whole object that is
 * none of the notes. It is one of zeros, too, so of what a handler leaves unset
 * the caller gets a 0. No claim rests on that.
 */
void *gives_room(size_t size);
void *gives_room(size_t size) { return NULL; }
bool is_no_note(size_t size, void *returned);
bool is_no_note(size_t size, void *returned) {
  return (returned != NULL) & IS_NO_NOTE(returned, size);
}
bool is_room(size_t size, void *returned);
bool is_room(size_t size, void *returned) {
  return bedrock_is_object(returned, size);
}
/* As elsewhere, which ends no object that a claim knows of. This one may. */
u64 ends(unsigned int times, unsigned long to, unsigned long size,
         unsigned long left, unsigned long note);
u64 ends(unsigned int times, unsigned long to, unsigned long size,
         unsigned long left, unsigned long note) {
  return 0;
}
#undef kvzalloc
#define kvzalloc(size, flags) (ELSEWHERE ? NULL : gives_room(size))
#undef strncmp
#define strncmp(name, prefix, size) reads_name()
#undef audit_file
#define audit_file(file) ((void)ELSEWHERE)
#define is_posix_acl_xattr(name) (ELSEWHERE != 0)
/* The map of a mount is at an address of nobody's stack, which its volatile
 * read does not say.
 */
#define mnt_idmap(mount) ((struct mnt_idmap *)any_memory())
#define file_mnt_idmap(file) ((struct mnt_idmap *)any_memory())
NAMES_ARE_FOUND
unsigned long any_word(void);
unsigned long any_word(void) { return 0; }
struct fd fdget(unsigned int fd) {
  (void)ELSEWHERE;
  return (struct fd){any_word()};
}
void fput(struct file *file) { (void)ELSEWHERE; }
void kvfree(const void *memory) {
  (void)ends(copied.times, copied.to, copied.size, copied.left, copied.note);
}
#undef kfree
#define kfree(memory) ((void)ELSEWHERE)

/* The access lists are attributes that fs/posix_acl.c gives. */
#define OF_ACL void *kvalue, size_t size
ssize_t gives_acl(OF_ACL);
ssize_t gives_acl(OF_ACL) { return 0; }
#define do_get_acl(idmap, dentry, name, value, size) gives_acl(value, size)

/* Owed by lib/strncpy_from_user.c: it writes nothing to the caller's memory. */
#undef strncpy_from_user
#define strncpy_from_user(to, from, size) ((long)any_answer())
/* Owed by fs/namei.c and fs/bad_inode.c: the same. */
#undef inode_permission
#define inode_permission(idmap, inode, mask) any_error()
#undef is_bad_inode
#define is_bad_inode(inode) (ELSEWHERE != 0)
/* The claim of capable.c, for any number. */
#undef capable
#define capable(capability) (ELSEWHERE != 0)
/* Owed by each security module: the same, and that the second gives a length,
 * with as many bytes if it is asked for them, or an error.
 */
#undef security_inode_getxattr
#define security_inode_getxattr(entry, name) any_error()
#undef security_inode_getsecurity
#define security_inode_getsecurity(idmap, inode, name, buffer, is_asked) \
  (*(buffer) = any_memory(), any_answer())
/* The handler of a file system. Owed by each of them. */
#define OF_HANDLER void *value, size_t size
int handler_get(OF_HANDLER);
int handler_get(OF_HANDLER) { return 0; }
GIVES_VALUE(handler_get, value, size, (OF_HANDLER), (OF_HANDLER, int returned))
#define get(handler, entry, inode, name, value, size) \
  get == NULL ? 0 : handler_get(value, size)

#include "xattr.c"
#undef get

#define OF_IMPORT struct xattr_name *kname, const char __user *name
GIVES_NO_MEMORY(import_xattr_name, (OF_IMPORT), (OF_IMPORT, int returned))
COPIES_NOTHING(import_xattr_name, (OF_IMPORT), (kname, name))
#define OF_VFS                                                      \
  struct mnt_idmap *idmap, struct dentry *dentry, const char *name, \
      void *value, size_t size
GIVES_VALUE(vfs_getxattr, value, size, (OF_VFS), (OF_VFS, ssize_t returned))
OF_VALUE(vfs_getxattr, size, (OF_VFS), (idmap, dentry, name, value, size))
GIVES_VALUE(gives_acl, kvalue, size, (OF_ACL), (OF_ACL, ssize_t returned))
/* At the start of each try: an answer of ESTALE has copied nothing. The size is
 * the caller's, or the most that a value has.
 */
bool tries_anew(const struct kernel_xattr_ctx *ctx, void __user *buffer,
                size_t count);
bool tries_anew(const struct kernel_xattr_ctx *ctx, void __user *buffer,
                size_t count) {
  return begins() & (ctx->value == buffer) & (ctx->size <= count) &
         ((ctx->size == 0) == (count == 0));
}

#define OF_GET                                                               \
  bool is_by_name, int fd, const char __user *path, const char __user *name, \
      void __user *buffer, size_t count
/* A size that says how much there is, for no room, comes without a copy. */
#define ANSWERS                                                    \
  (count == 0 ? !copied.times & ((answer >= 0) | IS_ERROR(answer)) \
              : SETS_ITS_ANSWER(answer, (unsigned long)buffer, count))
#define GETXATTR                                             \
  (is_by_name ? __do_sys_getxattr(path, name, buffer, count) \
              : __do_sys_fgetxattr(fd, name, buffer, count))
/* Of this it is taken for granted that vfs_getxattr and do_get_acl are asked as
 * theirs says, with room for as many bytes as they are told, or for none. Owed
 * by filename_getxattr: it asks again after ESTALE, and after the kvfree of one
 * try the prover knows no object, so not the next one's either.
 */
OF_ANSWER(getxattr_sets_what_it_answers, GETXATTR, (OF_GET), ANSWERS)
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(getxattr_sets_one_byte_less, GETXATTR, (OF_GET),
          (count == 0) | (answer <= 0) |
              IS_SET((unsigned long)buffer, (unsigned long)answer - 1))
OF_ANSWER(getxattr_never_answers_more_than_count, GETXATTR, (OF_GET),
          (answer < 0) | ((size_t)answer <= count))
/* Of an open file there is one try, and that it asks them so is shown. A file
 * of less than 0 is none, and is looked for by its name.
 */
bool asks_a_file(bool is_by_name, int fd);
bool asks_a_file(bool is_by_name, int fd) {
  return begins() & !is_by_name & (fd >= 0);
}
OF_ANSWER(getxattr_of_a_file_sets_its_answer, GETXATTR, (OF_GET), ANSWERS)
OF_ANSWER(getxattr_of_a_file_sets_one_less, GETXATTR, (OF_GET),
          (count == 0) | (answer <= 0) |
              IS_SET((unsigned long)buffer, (unsigned long)answer - 1))
/* Wrong of each: other threads run while it waits. */
LEAVES_A_BYTE(fdget_leaves_a_byte, fdget(0), false)
LEAVES_A_BYTE(kvzalloc_leaves_a_byte, kvzalloc(1, GFP_KERNEL), false)
