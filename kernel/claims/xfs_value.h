/* SPDX-License-Identifier: GPL-2.0-only */
/* What each function of XFS on the way to the value of an extended attribute
 * does with its args, for the claims about them. After xattr_value.h.
 */
#ifndef CLAIMS_XFS_VALUE_H
#define CLAIMS_XFS_VALUE_H

/* XFS takes a size for an int. So its claims are of a size that one can be, for
 * which that is the same number: what asks for 2^31 bytes or more is not
 * covered. With this they name the room as the functions of XFS do.
 */
#define AS_INT(size) ((size_t)(int)(size))
/* They are still as a claim of OF_LENGTH has set them. */
static __always_inline int keeps_args(const struct xfs_da_args *args,
                                      const void *value, size_t size) {
  return (args->value == value) & (args->valuelen == (int)size);
}
/* With the answer 0 they have the length of the value, which is at most the
 * `size` that they had, if any. The notes are as they were: nothing was copied
 * to the caller of the call, and nothing was written outside of the room.
 */
#define GIVES_LENGTH(answer, args, size, times, note)          \
  (keeps_notes(times, note) &                                  \
   ((((answer) == 0) & ((args)->valuelen >= 0) &               \
     (((size) == 0) | ((size_t)(args)->valuelen <= (size)))) | \
    IS_ERROR(answer)))
/* What the claims of OF_ARGS show of a function, for who calls it. It has how
 * things were before the call: the length that the args `had`, and the notes.
 */
#define OF_LENGTHS \
  struct xfs_da_args *args, int had, unsigned int times, unsigned long note
#define WITH_LENGTHS(args) args, (args)->valuelen, copied.times, copied.note
static __always_inline int have_room(OF_LENGTHS) {
  return (keeps_notes(times, note) & (args->valuelen == had) & (had >= 0)) &&
         HAS_ROOM(args->value, (size_t)had);
}
/* As the handler asks: the args name no block that the value would have. */
int gives_length(OF_LENGTHS);
int gives_length(OF_LENGTHS) { return 0; }
bool gives_length_first(OF_LENGTHS);
bool gives_length_first(OF_LENGTHS) {
  return args->rmtblkno == 0 && have_room(args, had, times, note);
}
bool gives_length_then(OF_LENGTHS, int returned);
bool gives_length_then(OF_LENGTHS, int returned) {
  return GIVES_LENGTH(returned, args, (size_t)had, times, note);
}
/* The same of an entry that was found, which may have such a block. */
int gives_length_of_found(OF_LENGTHS);
int gives_length_of_found(OF_LENGTHS) { return 0; }
bool gives_length_of_found_first(OF_LENGTHS);
bool gives_length_of_found_first(OF_LENGTHS) {
  return have_room(args, had, times, note);
}
bool gives_length_of_found_then(OF_LENGTHS, int returned);
bool gives_length_of_found_then(OF_LENGTHS, int returned) {
  return GIVES_LENGTH(returned, args, (size_t)had, times, note);
}
/* The claim that `call` does so, and two that are a little wrong, to see that
 * the prover finds it. The args are a variable, as those of the handler are.
 */
#define OF_ARGS(name, call)                                                  \
  OF_LENGTH(name##_gives_a_length, call,                                     \
            GIVES_LENGTH(answer, &asked, AS_INT(size), times, note))         \
  OF_LENGTH(                                                                 \
      name##_leaves_a_byte, call,                                            \
      (answer != 0) | (size == 0) | ((size_t)asked.valuelen < AS_INT(size))) \
  OF_LENGTH(name##_hides_its_length, call,                                   \
            (size != 0) | (answer != 0) | (asked.valuelen <= 0))
#define OF_LENGTH(name, call, holds)                               \
  bool name(struct xfs_buf *leaf, const struct xfs_da_args *given, \
            void *value, size_t size);                             \
  bool name(struct xfs_buf *leaf, const struct xfs_da_args *given, \
            void *value, size_t size) {                            \
    struct xfs_da_args asked = *given;                             \
    unsigned int times = copied.times;                             \
    unsigned long note = copied.note;                              \
    int answer;                                                    \
                                                                   \
    asked.value = value;                                           \
    asked.valuelen = (int)size;                                    \
    answer = call;                                                 \
    return holds;                                                  \
  }
/* What the handler asks with: see gives_length. */
bool is_asked(const struct xfs_da_args *given, void *value, size_t size);
bool is_asked(const struct xfs_da_args *given, void *value, size_t size) {
  return ((given->rmtblkno == 0) & (size <= INT_MAX)) &&
         HAS_ROOM(value, AS_INT(size));
}

#endif
