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
/* The notes are as they were, which may be any. The first byte after the room
 * may be the first one of `times`, and the last before it the last one of
 * `note`. So this tells also of zeros that are written there.
 */
static __always_inline int keeps_notes(unsigned int times, unsigned long note) {
  return (copied.times == times) & (copied.note == note);
}
/* It is not there, if `is_none`, or is a whole object of `size` bytes. The
 * prover knows an object by a fact that says no more, so this has an && of its
 * own. Not ||, which makes a way for each.
 */
#define IS_ROOM(is_none, value, size)                                          \
  (((unsigned int)(is_none) | (unsigned int)bedrock_is_object(value, size)) != \
   0)
bool bedrock_has_object(const void *place, size_t size);
/* `size` bytes may be written at `value`, or the size is 0 and nothing is known
 * of `value`. Those bytes may be a part of more, as of a buffer with room for a
 * 0 at its end. With || the prover has a way for each, and only so it knows a
 * part of an object after a call. What is given a size and no room may answer
 * more than the size, as ext4's handler does.
 */
#define HAS_ROOM(value, size)                                       \
  ((size) == 0 || ((((value) != NULL) & IS_NO_NOTE(value, size)) && \
                   bedrock_has_object(value, size)))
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
/* Wrong of what has COPIES_NONE: after the answer a 0 is written right after
 * the room, if any was, where a note may be.
 */
static __always_inline long clears_one_more(char *room, size_t size,
                                            long answer) {
  if (size) room[size] = 0;
  return answer;
}
#define CLEARS_ONE_MORE(name, value, size, parameters, given)                 \
  OF_ANSWER(name##_clears_one_more, clears_one_more(value, size, name given), \
            parameters, GIVES_A_VALUE(answer, size))

#endif
