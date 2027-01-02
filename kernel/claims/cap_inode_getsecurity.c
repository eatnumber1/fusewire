// SPDX-License-Identifier: GPL-2.0-only
/* What the capabilities, which each kernel has as a security module, answer if
 * they are asked for an attribute: a claim for the prover of bedrock.
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/fs.h>
#include <linux/lsm_hooks.h>
#include <linux/mnt_idmapping.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <linux/xattr.h>

#include "caller_memory.h"
#include "xattr_value.h"

#undef strcmp
#define strcmp(name, other) reads_name()
#define d_find_any_alias(inode) ((struct dentry *)any_memory())
#define dput(entry) ((void)ELSEWHERE)
/* Any user, or none. Owed by fs/mnt_idmapping.c and kernel/user_namespace.c:
 * they only read the maps.
 */
unsigned int any_id(void);
unsigned int any_id(void) { return 0; }
#undef current_user_ns
#define current_user_ns() ((struct user_namespace *)any_memory())
#define make_kuid(spaces, user) ((kuid_t){any_id()})
#define make_vfsuid(idmap, spaces, user) ((vfsuid_t){any_id()})
#define from_kuid(spaces, user) ((uid_t)any_id())

/* Owed by vfs_getxattr_alloc: it writes nothing to the caller's memory, and
 * gives an error, or as many bytes as it says. They are noted as where the last
 * copy went, of which no claim here asks.
 */
bool bedrock_has_object(const void *place, size_t size);
void *gives_bytes(int size);
void *gives_bytes(int size) { return NULL; }
bool is_apart_from_notes(int size, void *returned);
bool is_apart_from_notes(int size, void *returned) {
  return (size < 0) |
         ((returned != NULL) & IS_NO_NOTE(returned, (unsigned long)size));
}
bool has_bytes(int size, void *returned);
bool has_bytes(int size, void *returned) {
  return ((unsigned int)(size < 0) |
          (unsigned int)bedrock_has_object(returned, (size_t)size)) != 0;
}
/* Not a function, which would be given the address of a variable: to the prover
 * any other function may change that variable then.
 */
#define vfs_getxattr_alloc(idmap, entry, name, value, most, flags) \
  ({                                                               \
    int answer = any_answer();                                     \
                                                                   \
    *(value) = gives_bytes(answer);                                \
    copied.to = (unsigned long)*(value);                           \
    copied.size = (unsigned long)answer;                           \
    answer;                                                        \
  })
/* Owed by mm/slub.c: no memory, or a whole object that is none of the notes and
 * no part of the attribute, which is still there.
 */
void *gives_room(size_t size, unsigned long attribute, unsigned long length);
void *gives_room(size_t size, unsigned long attribute, unsigned long length) {
  return NULL;
}
bool is_another(size_t size, unsigned long attribute, unsigned long length,
                void *returned);
bool is_another(size_t size, unsigned long attribute, unsigned long length,
                void *returned) {
  return (returned == NULL) |
         (IS_NO_NOTE(returned, size) &
          are_apart((unsigned long)returned, size, (void *)attribute, length));
}
bool is_room(size_t size, unsigned long attribute, unsigned long length,
             void *returned);
bool is_room(size_t size, unsigned long attribute, unsigned long length,
             void *returned) {
  return IS_ROOM(returned == NULL, returned, size);
}
#undef kzalloc
#define kzalloc(room, flags) gives_room(room, copied.to, copied.size)
/* What was freed is noted, so that it is not what the caller gets. */
#undef kfree
#define kfree(memory) ((void)(copied.note = (unsigned long)(memory)))

#include "commoncap.c"

#define OF_ATTRIBUTE                                              \
  struct mnt_idmap *idmap, struct inode *inode, const char *name, \
      void **buffer, bool is_asked
/* The caller has a variable for the address. */
bool has_variable(void **buffer);
bool has_variable(void **buffer) {
  return (begins() & are_apart((unsigned long)buffer, sizeof(*buffer), &copied,
                               sizeof(copied))) &&
         bedrock_has_object(buffer, sizeof(*buffer));
}
/* While the user namespaces are gone through, the attribute is as it was: its
 * address, which three variables have, and its bytes.
 */
bool keeps_address(const char *tmpbuf, const struct vfs_cap_data *cap,
                   const struct vfs_ns_cap_data *nscap);
bool keeps_address(const char *tmpbuf, const struct vfs_cap_data *cap,
                   const struct vfs_ns_cap_data *nscap) {
  return begins() & (cap != NULL) & ((const void *)tmpbuf == cap) &
         ((nscap == NULL) | ((const void *)nscap == cap)) &
         (copied.to == (unsigned long)cap) &
         (copied.size == (nscap == NULL ? sizeof(*cap) : sizeof(*nscap))) &
         IS_NO_NOTE(cap, copied.size);
}
bool keeps_bytes(const struct vfs_cap_data *cap);
bool keeps_bytes(const struct vfs_cap_data *cap) {
  return bedrock_has_object(cap, copied.size);
}
/* It gives a length, with `count` bytes that are not freed if it is asked for
 * them, or an error. Nothing was copied to the caller of the system call.
 */
#define GIVES_BYTES(count)                                                   \
  (!copied.times & (IS_ERROR(answer) |                                       \
                    ((answer >= 0) & (!is_asked | ((unsigned long)*buffer != \
                                                   copied.note)))) &&        \
   ((unsigned int)(answer < 0) | (unsigned int)!is_asked |                   \
    (unsigned int)bedrock_has_object(*buffer, (size_t)(count))) != 0)
#define OF_CAPABILITY(claim, holds)                                      \
  OF_ANSWER(claim,                                                       \
            cap_inode_getsecurity(idmap, inode, name, buffer, is_asked), \
            (OF_ATTRIBUTE), holds)
OF_CAPABILITY(capability_gives_its_bytes, GIVES_BYTES(answer))
/* Each a little wrong, to see that the prover finds it. */
OF_CAPABILITY(capability_gives_one_byte_more, GIVES_BYTES(answer + 1))
OF_CAPABILITY(capability_hides_its_length, is_asked | (answer <= 0))
