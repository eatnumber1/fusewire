// SPDX-License-Identifier: GPL-2.0-only
/* What the kernel answers after it has asked each security module for an
 * attribute: a claim for the prover of bedrock.
 */
#include <linux/fs.h>
#include <linux/jump_label.h>
#include <linux/lsm_hooks.h>
#include <linux/security.h>
#include <linux/static_call.h>
#include <linux/uaccess.h>

#include "caller_memory.h"
#include "xattr_value.h"

/* A place in the list of a hook that is off is as one whose function gives what
 * the hook gives without any.
 */
#undef static_branch_unlikely
#define static_branch_unlikely(key) 1
/* The place by its name, not by way of a variable. */
#undef static_call
#define static_call(name) STATIC_CALL_TRAMP(name)

#include "security.c"

bool bedrock_has_object(const void *place, size_t size);
#define OF_ATTRIBUTE                                              \
  struct mnt_idmap *idmap, struct inode *inode, const char *name, \
      void **buffer, bool is_asked
/* The caller has a variable for the address. */
#define HAS_VARIABLE                                                      \
  ((begins() & are_apart((unsigned long)buffer, sizeof(*buffer), &copied, \
                         sizeof(copied))) &&                              \
   bedrock_has_object(buffer, sizeof(*buffer)))
/* `answer` is a length or an error. Nothing was copied to the caller of the
 * system call.
 */
#define GIVES_LENGTH(answer) (begins() & ((answer >= 0) | IS_ERROR(answer)))
bool has_variable(OF_ATTRIBUTE);
bool has_variable(OF_ATTRIBUTE) { return HAS_VARIABLE; }
/* Owed by the function of each module that is in the list of this hook: that,
 * with as many bytes if it is asked for them. And it frees nothing that its
 * caller has.
 */
bool gives_length(OF_ATTRIBUTE, int returned);
bool gives_length(OF_ATTRIBUTE, int returned) { return GIVES_LENGTH(returned); }
bool gives_bytes(OF_ATTRIBUTE, int returned);
bool gives_bytes(OF_ATTRIBUTE, int returned) {
  return ((unsigned int)(returned < 0) | (unsigned int)!is_asked |
          (unsigned int)bedrock_has_object(*buffer, (size_t)returned)) != 0;
}

/* With || here, as the prover finds the object only on a way on which it is
 * known that there is one.
 */
#define HAS_BYTES(count) \
  (answer < 0 || !is_asked || bedrock_has_object(*buffer, (size_t)(count)))
#define OF_MODULES(claim, holds)                                              \
  OF_ANSWER(claim,                                                            \
            security_inode_getsecurity(idmap, inode, name, buffer, is_asked), \
            (OF_ATTRIBUTE), holds)
OF_MODULES(modules_give_their_bytes, GIVES_LENGTH(answer) && HAS_BYTES(answer))
/* Each a little wrong, to see that the prover finds it. */
OF_MODULES(modules_give_one_byte_more,
           GIVES_LENGTH(answer) && HAS_BYTES(answer + 1))
OF_MODULES(modules_hide_their_length, is_asked | (answer <= 0))
