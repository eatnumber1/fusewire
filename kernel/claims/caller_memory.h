/* SPDX-License-Identifier: GPL-2.0-only */
/* What a system call writes to its caller's memory, for the claims about calls.
 * A source of the kernel includes this after all its own headers, so that the
 * two macros take the place of the kernel's. Owed by arch/x86 and
 * lib/usercopy.c: copy_to_user writes the first bytes of `size` at `to`, all
 * but as many as it returns, and no others; and put_user writes the bytes of
 * the type that `to` points to, or returns EFAULT. And check_copy_size refuses
 * more than INT_MAX bytes, as a count below 0 is.
 */
#ifndef CLAIMS_CALLER_MEMORY_H
#define CLAIMS_CALLER_MEMORY_H

/* All of this is claimed of a kernel with CONFIG_INIT_STACK_ALL_ZERO, as those
 * of our guests are. There the compiler (-ftrivial-auto-var-init=zero) sets
 * each variable of a function that its source leaves unset. So a byte that is
 * copied though nobody set it is a 0 here, and no claim sees that. Of a kernel
 * without this option nothing is claimed.
 */

struct copied {
  unsigned int times; /* as often was copied */
  unsigned long to;   /* where, the last time */
  unsigned long size; /* and how many bytes */
  unsigned long left; /* and how many of them were not */
  unsigned long note; /* what else one claim has to know */
} copied;
unsigned long leaves(unsigned long size);
unsigned long leaves(unsigned long size) { return 0; }
bool leaves_then(unsigned long size, unsigned long returned);
bool leaves_then(unsigned long size, unsigned long returned) {
  return returned <= size;
}
/* What else is called, and what other threads do meanwhile, may change any
 * memory but the notes of a claim, which the kernel does not know. It gives any
 * number of 64 bits, so that a cast of it to any type has each value.
 */
u64 elsewhere(unsigned int times, unsigned long to, unsigned long size,
              unsigned long left, unsigned long note);
u64 elsewhere(unsigned int times, unsigned long to, unsigned long size,
              unsigned long left, unsigned long note) {
  return 0;
}
bool elsewhere_then(unsigned int times, unsigned long to, unsigned long size,
                    unsigned long left, unsigned long note, u64 returned);
bool elsewhere_then(unsigned int times, unsigned long to, unsigned long size,
                    unsigned long left, unsigned long note, u64 returned) {
  return (copied.times == times) & (copied.to == to) & (copied.size == size) &
         (copied.left == left) & (copied.note == note);
}
#define ELSEWHERE \
  elsewhere(copied.times, copied.to, copied.size, copied.left, copied.note)
/* A page of the caller's that is not there is waited for, so other threads may
 * have their turn.
 */
static __always_inline unsigned long copies(const void __user *to,
                                            unsigned long size) {
  if (size > INT_MAX) return size;
  copied.times++;
  copied.to = (unsigned long)to;
  copied.size = size;
  copied.left = leaves(size);
  (void)ELSEWHERE;
  return copied.left;
}
#undef copy_to_user
#define copy_to_user(to, from, size) copies(to, size)
#undef put_user
#define put_user(value, to) \
  ((void)(value), copies(to, sizeof(*(to))) ? -EFAULT : 0)
/* What is read from the caller may be any number. */
#undef get_user
#define get_user(value, from) \
  ((value) = (__typeof__(value))ELSEWHERE, ELSEWHERE)
#undef spin_lock
#define spin_lock(lock) ((void)ELSEWHERE)
#undef spin_unlock
#define spin_unlock(lock) ((void)ELSEWHERE)

/* Neither is a part of the other: of `size` bytes at `start`, and of a note. */
static __always_inline int are_apart(unsigned long start, unsigned long size,
                                     const void *note,
                                     unsigned long note_size) {
  unsigned long note_start = (unsigned long)note;

  return (int)(start - note_start >= note_size) &
         (int)(note_start - start >= size);
}

#ifdef NOTES_ARE_ANY
/* For claims about what copies nothing: the notes are as they were at first,
 * which may be anything. With notes of 0 a claim does not see a 0 that is
 * written there, such as one right after the room that a function was given.
 * Nobody writes to what is const, so no room has a part of it.
 */
extern const struct at_first {
  unsigned int times;
  unsigned long note;
} at_first;
bool begins(void);
bool begins(void) {
  return (copied.times == at_first.times) & (copied.note == at_first.note);
}
#define WAS_COPIED (!begins())
#define IS_OFF_THE_NOTES(at, size)                \
  (are_apart(at, size, &copied, sizeof(copied)) & \
   are_apart(at, size, &at_first, sizeof(at_first)))
#else
/* Nothing was copied yet. */
bool begins(void);
bool begins(void) { return !copied.times & !copied.note; }
#define WAS_COPIED copied.times
#define IS_OFF_THE_NOTES(at, size) are_apart(at, size, &copied, sizeof(copied))
#endif
/* The same for claims that have no note of their own. */
bool nothing_is_copied(void);
bool nothing_is_copied(void) { return !copied.times; }

#define IS_ERROR(answer) (((answer) < 0) & ((answer) >= -MAX_ERRNO))
/* 0 or an error, as what is called answers that only may refuse. */
static __always_inline int any_error(void) {
  int error = ELSEWHERE;

  return IS_ERROR(error) ? error : 0;
}
/* A function that is not given the caller's memory writes nothing there. It
 * comes before all that is copied. Owed by each such function: that, and that
 * it returns 0 or an error.
 */
#define GIVES_NO_MEMORY(name, parameters, and_returned) \
  GIVES_ONLY(name, parameters, and_returned, 1)
/* The same of one of which more has to hold. */
#define GIVES_ONLY(name, parameters, and_returned, also)      \
  bool name##_first parameters;                               \
  bool name##_first parameters { return begins() && also; }   \
  bool name##_then and_returned;                              \
  bool name##_then and_returned {                             \
    return begins() & ((returned == 0) | IS_ERROR(returned)); \
  }
/* No byte outside of `count` at `at` was written, and EFAULT is the only error
 * after which one within may be.
 */
#define WRITES_WITHIN(answer, at, count)                        \
  (!copied.times | ((copied.times == 1) & (copied.to == (at)) & \
                    (copied.size <= (count)) & ((answer) == -EFAULT)))
/* The first `count` bytes at `at` were set. */
#define IS_SET(at, count)                                                 \
  ((copied.times == 1) & (copied.to == (at)) & (copied.size == (count)) & \
   (copied.left == 0))
/* With the answer 0 each of `count` bytes at `at` was set. */
#define SETS(answer, at, count)            \
  ((((answer) == 0) & IS_SET(at, count)) | \
   (IS_ERROR(answer) & WRITES_WITHIN(answer, at, count)))
/* The answer is at most `count`, and as many bytes at `at` were set. */
#define SETS_ITS_ANSWER(answer, at, count)                   \
  ((((answer) >= 0) & ((unsigned long)(answer) <= (count)) & \
    (IS_SET(at, (unsigned long)(answer)) |                   \
     (((answer) == 0) & !copied.times))) |                   \
   (IS_ERROR(answer) & WRITES_WITHIN(answer, at, count)))
/* A claim `name` about the `answer` of a call. */
#define OF_ANSWER(name, call, parameters, holds) \
  bool name parameters;                          \
  bool name parameters {                         \
    long answer = call;                          \
                                                 \
    return holds;                                \
  }
/* A claim that `call` leaves each byte as it was that is none of the notes. It
 * is wrong of each stand-in for what may sleep, as other threads run then. The
 * prover has to find that, or the stand-in says too much.
 */
#define LEAVES_A_BYTE(name, call, is_a_note)                             \
  bool name(const char *place);                                          \
  bool name(const char *place) {                                         \
    char before = *place;                                                \
                                                                         \
    (void)(call);                                                        \
    return (is_a_note) | (*place == before) |                            \
           !are_apart((unsigned long)place, 1, &copied, sizeof(copied)); \
  }
/* That a function copies nothing, and gives 0 or an error. The two claims after
 * that are a little wrong, to see that the prover finds it. Where a claim reads
 * a note before the call, the prover learns that the notes are no part of an
 * object that it is given.
 */
#define COPIES_NOTHING(name, parameters, given)                             \
  OF_ANSWER(name##_copies_nothing, WAS_COPIED ? 0 : name given, parameters, \
            !WAS_COPIED & ((answer == 0) | IS_ERROR(answer)))               \
  OF_ANSWER(name##_never_fails, WAS_COPIED ? 0 : name given, parameters,    \
            !WAS_COPIED & (answer == 0))                                    \
  OF_ANSWER(name##_always_fails, WAS_COPIED ? 0 : name given, parameters,   \
            !WAS_COPIED & IS_ERROR(answer))
void *any_memory(void);
void *any_memory(void) { return NULL; }
/* What is given a kstat of the kernel's. The caller gives all of a variable. */
bool bedrock_is_object(const void *place, size_t size);
#define IS_ALL bedrock_is_object(stat, sizeof(*stat))
/* The same as numbers, which stays so when other threads had their turn. The
 * claim granted_of_a_whole_variable shows that it says no more.
 */
#define IS_APART \
  are_apart((unsigned long)stat, sizeof(*stat), &copied, sizeof(copied))
bool is_apart(struct kstat *stat);
bool is_apart(struct kstat *stat) { return begins() & IS_APART; }
/* The size of a block. Owed by who makes an inode: its shift is that of one. */
#define i_blocksize(inode) ((unsigned int)ELSEWHERE)
/* That `getattr` of a file system copies nothing, and gives 0 or an error. The
 * two claims after that are a little wrong, to see that the prover finds it.
 */
#define OF_GETATTR                                                      \
  struct mnt_idmap *idmap, const struct path *path, struct kstat *stat, \
      u32 request_mask, unsigned int query_flags
#define GETATTR_COPIES_NOTHING(getattr)                                       \
  OF_ANSWER(getattr##_copies_nothing,                                         \
            getattr(idmap, path, stat, request_mask, query_flags),            \
            (OF_GETATTR), !copied.times & ((answer == 0) | IS_ERROR(answer))) \
  OF_ANSWER(getattr##_always_fails,                                           \
            getattr(idmap, path, stat, request_mask, query_flags),            \
            (OF_GETATTR), !copied.times & IS_ERROR(answer))                   \
  bool getattr##_leaves_the_mask(OF_GETATTR);                                 \
  bool getattr##_leaves_the_mask(OF_GETATTR) {                                \
    u64 mask = stat->attributes_mask;                                         \
                                                                              \
    getattr(idmap, path, stat, request_mask, query_flags);                    \
    return !copied.times & (stat->attributes_mask == mask);                   \
  }
/* Any user and group that a mount maps, or none. Owed by fs/mnt_idmapping.c. */
#define i_uid_into_vfsuid(idmap, inode) ((vfsuid_t){(uid_t)ELSEWHERE})
#define i_gid_into_vfsgid(idmap, inode) ((vfsgid_t){(gid_t)ELSEWHERE})
/* For a source whose calls take a name: it is found, or not. */
#define NAMES_ARE_FOUND                                                   \
  struct filename *getname_flags(const char __user *name, int flags) {    \
    (void)ELSEWHERE;                                                      \
    return any_memory();                                                  \
  }                                                                       \
  struct filename *__getname_maybe_null(const char __user *name) {        \
    (void)ELSEWHERE;                                                      \
    return any_memory();                                                  \
  }                                                                       \
  void putname(struct filename *name) { (void)ELSEWHERE; }                \
  int filename_lookup(int dfd, struct filename *name, unsigned int flags, \
                      struct path *path, const struct path *root);        \
  int filename_lookup(int dfd, struct filename *name, unsigned int flags, \
                      struct path *path, const struct path *root) {       \
    path->mnt = any_memory();                                             \
    path->dentry = any_memory();                                          \
    return any_error();                                                   \
  }                                                                       \
  void path_put(const struct path *path) { (void)ELSEWHERE; }
/* A claim about one command of a file system's ioctl. */
#define OF_IOCTL(name, handler, command, holds)     \
  bool name(struct file *file, unsigned long arg);  \
  bool name(struct file *file, unsigned long arg) { \
    long answer = handler(file, command, arg);      \
                                                    \
    return holds;                                   \
  }
#endif
