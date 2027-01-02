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

#undef kvzalloc
#define kvzalloc(size, flags) ((void)ELSEWHERE, any_memory())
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
void kvfree(const void *memory) { (void)ELSEWHERE; }

/* The access lists are attributes that fs/posix_acl.c gives. */
#define OF_ACL void *kvalue, size_t size
ssize_t gives_acl(OF_ACL);
ssize_t gives_acl(OF_ACL) { return 0; }
#define do_get_acl(idmap, dentry, name, value, size) gives_acl(value, size)

#include "xattr.c"

#define OF_IMPORT struct xattr_name *kname, const char __user *name
GIVES_NO_MEMORY(import_xattr_name, (OF_IMPORT), (OF_IMPORT, int returned))
/* What a file system gives is as much as there is room for, or what it would
 * need, if it is asked with no room. Owed by each file system: with more, the
 * copy itself would read past the kernel's buffer.
 */
#define OF_VALUE                                                    \
  struct mnt_idmap *idmap, struct dentry *dentry, const char *name, \
      void *value, size_t size
#define GIVES_A_VALUE(name, ...)                                             \
  bool name##_first(__VA_ARGS__);                                            \
  bool name##_first(__VA_ARGS__) { return !copied.times & !copied.note; }    \
  bool name##_then(__VA_ARGS__, ssize_t returned);                           \
  bool name##_then(__VA_ARGS__, ssize_t returned) {                          \
    return !copied.times & !copied.note &                                    \
           (((returned >= 0) & ((size == 0) | ((size_t)returned <= size))) | \
            IS_ERROR(returned));                                             \
  }
GIVES_A_VALUE(vfs_getxattr, OF_VALUE)
GIVES_A_VALUE(gives_acl, OF_ACL)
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
OF_ANSWER(getxattr_sets_what_it_answers, GETXATTR, (OF_GET), ANSWERS)
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(getxattr_sets_one_byte_less, GETXATTR, (OF_GET),
          (count == 0) | (answer <= 0) |
              IS_SET((unsigned long)buffer, (unsigned long)answer - 1))
OF_ANSWER(getxattr_never_answers_more_than_count, GETXATTR, (OF_GET),
          (answer < 0) | ((size_t)answer <= count))
/* This is wrong. */
LEAVES_A_BYTE(fdget_leaves_a_byte, fdget(0), false)
