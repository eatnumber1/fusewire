// SPDX-License-Identifier: GPL-2.0-only
/* Where getdents64 writes to its caller's memory: claims for the prover of
 * bedrock. Places are counted from the caller's buffer.
 */
#include <linux/compat.h>
#include <linux/dirent.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fsnotify.h>
#include <linux/kernel.h>
#include <linux/security.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>

struct listing {
  unsigned long buffer;    /* the caller's memory */
  unsigned long count;     /* and how much there is */
  unsigned long end;       /* where the last write ended */
  unsigned int is_outside; /* something was written outside of the buffer */
} at;

/* What else is called, and what other threads do meanwhile, may change any
 * memory but these notes, which the kernel does not know.
 */
#define NOTES                                                   \
  unsigned long buffer, unsigned long count, unsigned long end, \
      unsigned int is_outside
u64 meanwhile(NOTES);
u64 meanwhile(NOTES) { return 0; }
bool meanwhile_then(NOTES, u64 returned);
bool meanwhile_then(NOTES, u64 returned) {
  return (at.buffer == buffer) & (at.count == count) & (at.end == end) &
         (at.is_outside == is_outside);
}
#define ELSEWHERE meanwhile(at.buffer, at.count, at.end, at.is_outside)
#define IS_ERROR(answer) (((answer) < 0) & ((answer) >= -MAX_ERRNO))
static __always_inline int any_error(void) {
  int error = ELSEWHERE;

  return IS_ERROR(error) ? error : 0;
}
unsigned long any_number(void);
unsigned long any_number(void) { return 0; }

/* A way on which something is not so counts as a write outside of the buffer.
 * It makes a claim say more, and gives the solver its work in steps.
 */
static __always_inline void has_to_be(bool holds) {
  if (!holds) at.is_outside = 1;
}
/* A write of `size` bytes, of which some may fail. Owed by arch/x86: it writes
 * no others, and none of the kernel's memory. Other threads may have their turn
 * while a page that is not there is waited for.
 */
static __always_inline int fails(const void __user *to, unsigned long size) {
  unsigned long first = (unsigned long)to - at.buffer;

  has_to_be((first <= at.count) & (size <= at.count - first));
  at.end = first + size;
  (void)ELSEWHERE;
  return any_number() != 0;
}
/* A record begins, with a name of `name` bytes, which is its 20th and on. */
static __always_inline int begins_record(const void __user *record, int size,
                                         int name) {
  unsigned long first = (unsigned long)record - at.buffer;

  has_to_be(20 + name <= size);
  has_to_be(first <= at.count);
  has_to_be((unsigned long)(long)size <= at.count - first);
  has_to_be(first + 20 + (unsigned long)(long)name <= at.count);
  return any_number() == 0;
}
/* For old_readdir, which has no such variable. Nothing is claimed of it. */
enum { reclen = 0 };
#undef unsafe_put_user
#define unsafe_put_user(value, to, label)     \
  do {                                        \
    (void)(value);                            \
    if (fails(to, sizeof(*(to)))) goto label; \
  } while (0)
#undef unsafe_copy_to_user
#define unsafe_copy_to_user(to, from, size, label) \
  do {                                             \
    if (fails(to, size)) goto label;               \
  } while (0)
#undef put_user
#define put_user(value, to) \
  ((void)(value), fails(to, sizeof(*(to))) ? -EFAULT : 0)
#undef user_write_access_begin
#define user_write_access_begin(to, size) begins_record(dirent, reclen, namlen)
#undef user_write_access_end
#define user_write_access_end() ((void)0)
#undef scoped_user_write_access_size
#define scoped_user_write_access_size(to, size, label) \
  if (!begins_record(dirent, reclen, namlen))          \
    goto label;                                        \
  else
#undef memchr
#define memchr(text, sign, size) (any_number() != 0)
#undef signal_pending
#define signal_pending(task) (any_number() != 0)
#undef security_file_permission
#define security_file_permission(file, mask) any_error()
#undef fsnotify_file_perm
#define fsnotify_file_perm(file, mask) any_error()
#undef down_read_killable
#define down_read_killable(lock) any_error()
#undef inode_unlock_shared
#define inode_unlock_shared(inode) ((void)ELSEWHERE)
#undef fsnotify_access
#define fsnotify_access(file) ((void)ELSEWHERE)
#undef file_accessed
#define file_accessed(file) ((void)ELSEWHERE)
/* The open file, an object of its own. What is in it may be anything. */
struct file opened;
#undef fd_file
#define fd_file(f) (&opened)
struct fd fdget_pos(unsigned int fd) {
  (void)ELSEWHERE;
  return (struct fd){any_number()};
}
void __f_unlock_pos(struct file *file) { (void)ELSEWHERE; }
void fput(struct file *file) { (void)ELSEWHERE; }

/* A file system gives any number of names to the function that it is given, and
 * goes on or not, whatever that says. Owed by each: it changes nothing else of
 * the context but the position, and gives 0 or an error.
 */
static int iterates(struct dir_context *ctx);
#define iterate_shared(file, ctx) iterate_shared ? iterates(ctx) : 0

#include "readdir.c"

static noinline int iterates(struct dir_context *ctx) {
  /* What holds after each name has this by its name. */
  struct getdents_callback64 *given __maybe_unused =
      container_of(ctx, struct getdents_callback64, ctx);

  while (ELSEWHERE) {
    ctx->pos = (loff_t)any_number();
    filldir64(ctx, (const char *)any_number(), (int)any_number(),
              (loff_t)any_number(), any_number(), (unsigned int)any_number());
  }
  ctx->pos = (loff_t)any_number();
  return any_error();
}

/* What holds after each name, where the records so far end at `end`, `left`
 * bytes are left, and the last record has `last`.
 */
#define AFTER_EACH_NAME(part, holds)                                   \
  bool part(const struct getdents_callback64 *given);                  \
  bool part(const struct getdents_callback64 *given) {                 \
    unsigned long end = (unsigned long)given->current_dir - at.buffer; \
    unsigned long left = (unsigned long)(long)given->ctx.count;        \
    unsigned long last = (unsigned long)(long)given->prev_reclen;      \
                                                                       \
    (void)end, (void)left, (void)last;                                 \
    return holds;                                                      \
  }
/* No name is empty, so that the last d_off is in the buffer. A caller with more
 * than INT_MAX bytes gets no record.
 */
AFTER_EACH_NAME(stays_within,
                (at.is_outside == 0) & (at.count <= UINT_MAX) &
                    (((at.count <= INT_MAX) & (end <= at.count) &
                      (at.count - end == left)) |
                     ((end == 0) &
                      (left == (unsigned long)(long)(int)at.count))) &
                    ((last != 0) == (end != 0)) & (last <= end) &
                    ((last == 0) | (last - 24 <= 4096)))
/* What it answers if it gives none. */
AFTER_EACH_NAME(has_an_error_or_none,
                (given->error == 0) | IS_ERROR(given->error))
/* Not so: a name that fails has written a part of its record. */
AFTER_EACH_NAME(writes_no_part, at.end <= end)

/* What getdents64 was given is still what the notes say. */
bool is_of_the_caller(unsigned int count);
bool is_of_the_caller(unsigned int count) { return at.count == count; }

/* Of 7.4 and later, whose iterate_dir has a flag. */
bool is_a_flag(unsigned char locked);
bool is_a_flag(unsigned char locked) { return locked <= 1; }

#define OF_LISTING \
  unsigned int fd, struct linux_dirent64 __user *buffer, unsigned int room
bool is_given(OF_LISTING);
bool is_given(OF_LISTING) {
  return (at.buffer == (unsigned long)buffer) & (at.count == room) &
         !at.is_outside & !at.end;
}
#define OF_ANSWER(name, holds)                           \
  bool name(OF_LISTING);                                 \
  bool name(OF_LISTING) {                                \
    long answer = __do_sys_getdents64(fd, buffer, room); \
                                                         \
    return !at.is_outside & (holds);                     \
  }
/* It writes within the buffer alone, and gives an error or at most how much
 * there is. Which bytes it sets is not said, nor that those after its answer
 * are left: a name that fails may have written there.
 */
OF_ANSWER(getdents64_writes_within_its_room,
          IS_ERROR(answer) | ((answer >= 0) & ((unsigned long)answer <= room)))
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(getdents64_answers_less_than_count,
          IS_ERROR(answer) | !room |
              ((answer >= 0) & ((unsigned long)answer < room)))
OF_ANSWER(getdents64_writes_within_its_answer,
          IS_ERROR(answer) | (at.end <= (unsigned long)answer))
/* A claim that `call` leaves each byte as it was that is none of the notes. It
 * is wrong of each stand-in for what may sleep, as other threads run then. The
 * prover has to find that, or the stand-in says too much.
 */
#define LEAVES_A_BYTE(name, call)                                     \
  bool name(const char *place);                                       \
  bool name(const char *place) {                                      \
    char before = *place;                                             \
                                                                      \
    (void)(call);                                                     \
    return ((unsigned long)place - (unsigned long)&at < sizeof(at)) | \
           (*place == before);                                        \
  }
LEAVES_A_BYTE(fdget_pos_leaves_a_byte, fdget_pos(0))
LEAVES_A_BYTE(write_leaves_a_byte, fails(NULL, 1))
