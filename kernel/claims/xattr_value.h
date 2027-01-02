/* SPDX-License-Identifier: GPL-2.0-only */
/* What is asked for the value of an extended attribute, for the claims about
 * each function on the way of getxattr: the kernel's own, and the handler of
 * each file system. After caller_memory.h.
 */
#ifndef CLAIMS_XATTR_VALUE_H
#define CLAIMS_XATTR_VALUE_H

/* None of `size` bytes at `value` is one of the notes. */
#define IS_NO_NOTE(value, size) \
  (((size) == 0) |              \
   are_apart((unsigned long)(value), size, &copied, sizeof(copied)))
/* It is not there, if `is_none`, or is a whole object of `size` bytes. The
 * prover knows an object by a fact that says no more, so this has an && of its
 * own. Not ||, which makes a way for each.
 */
#define IS_ROOM(is_none, value, size)                                          \
  (((unsigned int)(is_none) | (unsigned int)bedrock_is_object(value, size)) != \
   0)
/* A value of at most 65536 bytes is asked for with room for `size` bytes, and
 * how long it is with no room and the size 0. What is given a size and no room
 * may answer more than the size, as ext4's handler does.
 */
#define HAS_ROOM(value, size)                                          \
  ((((value) == NULL) == ((size) == 0)) & ((size) <= XATTR_SIZE_MAX) & \
   IS_NO_NOTE(value, size)) &&                                         \
      IS_ROOM((size) == 0, value, size)
/* How long the value is, which is at most the room that there was, if any was;
 * or an error. Nothing was copied to the caller of the system call.
 */
#define GIVES_A_VALUE(answer, size)                                      \
  (begins() & ((((answer) >= 0) &                                        \
                (((size) == 0) | ((unsigned long)(answer) <= (size)))) | \
               IS_ERROR(answer)))
/* A length, or an error. */
static __always_inline int any_answer(void) {
  int answer = ELSEWHERE;

  return answer >= -MAX_ERRNO ? answer : 0;
}
/* What only reads a name. It gives any number, as elsewhere does. */
u64 reads_name(void);
u64 reads_name(void) { return 0; }

/* What is taken for granted of `name`, which has a `value` and its `size` among
 * its parameters.
 */
#define GIVES_VALUE(name, value, size, parameters, and_returned)             \
  bool name##_first parameters;                                              \
  bool name##_first parameters { return begins() && HAS_ROOM(value, size); } \
  bool name##_then and_returned;                                             \
  bool name##_then and_returned { return GIVES_A_VALUE(returned, size); }
/* The claim that it is so. The two claims after that are a little wrong, to see
 * that the prover finds it.
 */
#define OF_VALUE(name, size, parameters, given)                       \
  OF_ANSWER(name##_gives_a_value, name given, parameters,             \
            GIVES_A_VALUE(answer, size))                              \
  OF_ANSWER(name##_leaves_a_byte, name given, parameters,             \
            (answer < 0) | ((size) == 0) | ((size_t)answer < (size))) \
  OF_ANSWER(name##_hides_its_length, name given, parameters,          \
            ((size) != 0) | (answer <= 0))

#endif
