// SPDX-License-Identifier: GPL-2.0-only
/* Where the text is that the two functions give which name a file without a
 * path of its own, as a pipe or a socket: claims for the prover of bedrock.
 * d_path hands its buffer to one of them, through the d_dname of the file
 * system.
 */
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/prefetch.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>

#include "caller_memory.h"

unsigned long any_word(void);
unsigned long any_word(void) { return 0; }

/* Each write to the text. The notes have where its buffer begins and how large
 * it is, and may have the dentry that is named. It returns whether it failed.
 */
#define OF_WRITE                                                  \
  unsigned long to, unsigned long size, unsigned int times,       \
      unsigned long text, unsigned long room, unsigned long left, \
      unsigned long entry
int writes(OF_WRITE);
int writes(OF_WRITE) { return 0; }
/* It is within the buffer. */
bool writes_first(unsigned long to, unsigned long size, unsigned long text,
                  unsigned long room);
bool writes_first(unsigned long to, unsigned long size, unsigned long text,
                  unsigned long room) {
  return (to - text <= room) & (size <= room - (to - text));
}
bool writes_then(OF_WRITE, int returned);
bool writes_then(OF_WRITE, int returned) {
  return elsewhere_then(times, text, room, left, entry, returned);
}
/* Owed by fs/dcache.c, and by who gives the buffer: the dentry is no part of
 * it, nobody gives such a file another name, and no name has 2^31 bytes or
 * more, or prepend() would write behind the buffer.
 */
bool keeps_the_name_short(OF_WRITE, int returned);
bool keeps_the_name_short(OF_WRITE, int returned) {
  return ((const struct dentry *)entry)->d_name.len <= INT_MAX;
}
#define WRITES(place, bytes)                                                 \
  writes((unsigned long)(place), (unsigned long)(long)(bytes), copied.times, \
         copied.to, copied.size, copied.left, copied.note)
#define copy_from_kernel_nofault(to, from, bytes) \
  ((void)(from), WRITES(to, bytes))
#undef memset
#define memset(to, value, bytes) ((void)WRITES(to, bytes))
#undef memcpy
#define memcpy(to, from, bytes) \
  ((void)(from), (void)WRITES(to, bytes), (void *)(to))
#undef memmove
#define memmove(to, from, bytes) memcpy(to, from, bytes)
/* Owed by lib/vsprintf.c: it writes no more than `size` bytes, and gives how
 * many it would write if it could, without the 0 at the end and less than
 * INT_MAX. Up to 7.0 dynamic_dname has it write to an array of its own.
 */
#define IS_AN_ARRAY(to) \
  (!__builtin_types_compatible_p(__typeof__(to), __typeof__(&(to)[0])))
#undef vsnprintf
#define vsnprintf(to, size, format, values)                            \
  ({                                                                   \
    _Static_assert(                                                    \
        __builtin_choose_expr(IS_AN_ARRAY(to), size, 0) <= sizeof(to), \
        "within the array");                                           \
    (void)(format);                                                    \
    (void)__builtin_choose_expr(IS_AN_ARRAY(to), 0, WRITES(to, size)); \
    (int)(any_word() % INT_MAX);                                       \
  })
#undef va_start
#define va_start(values, last) ((void)(values))
#undef va_end
#define va_end(values) ((void)(values))

#include "d_path.c"

/* The buffer of who asks: proc_pid_readlink gives a page. */
bool bedrock_has_object(const void *place, size_t size);
bool has_a_buffer(char *text, int size);
bool has_a_buffer(char *text, int size) {
  return bedrock_has_object(text, (unsigned long)(long)size) &&
         begins() & (copied.to == (unsigned long)text) &
             (copied.size == (unsigned long)(long)size) & (size > 0) &
             ((unsigned long)text <= -4096UL - (unsigned long)(long)size) &
             are_apart((unsigned long)text, (unsigned long)(long)size, &copied,
                       sizeof(copied));
}
bool has_a_name(struct dentry *entry, char *text, int size);
bool has_a_name(struct dentry *entry, char *text, int size) {
  return bedrock_has_object(entry, sizeof(*entry)) &&
         has_a_buffer(text, size) && entry->d_name.len <= INT_MAX;
}

/* The text begins within the buffer, or there is an error in its place. */
#define BEGINS_WITHIN ((unsigned long)(first - text) < (unsigned long)size)
#define IS_TEXT_OR_ERROR ((int)IS_ERR(first) | (int)BEGINS_WITHIN)
#define OF_DYNAMIC_NAME(name, holds)                     \
  bool name(char *text, int size);                       \
  bool name(char *text, int size) {                      \
    char *first = dynamic_dname(text, size, "anything"); \
                                                         \
    return holds;                                        \
  }
OF_DYNAMIC_NAME(dynamic_name_is_in_its_buffer, IS_TEXT_OR_ERROR)
#define OF_SIMPLE_NAME(name, holds)                       \
  bool name(struct dentry *entry, char *text, int size);  \
  bool name(struct dentry *entry, char *text, int size) { \
    char *first;                                          \
                                                          \
    copied.note = (unsigned long)entry;                   \
    first = simple_dname(entry, text, size);              \
    return holds;                                         \
  }
OF_SIMPLE_NAME(simple_name_is_in_its_buffer, IS_TEXT_OR_ERROR)
/* Each a little wrong, to see that the prover finds it. */
OF_DYNAMIC_NAME(dynamic_name_is_never_an_error, BEGINS_WITHIN)
OF_DYNAMIC_NAME(dynamic_name_is_always_an_error, IS_ERR(first))
OF_SIMPLE_NAME(simple_name_is_never_an_error, BEGINS_WITHIN)
OF_SIMPLE_NAME(simple_name_is_always_an_error, IS_ERR(first))
