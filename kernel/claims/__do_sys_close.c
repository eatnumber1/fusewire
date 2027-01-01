// SPDX-License-Identifier: GPL-2.0-only
/* What close(2) returns of a file with a `flush`: claims for the prover of
 * bedrock about close of fs/open.c. This is compiled as a file of the kernel's
 * fs and is in no program of fusewire.
 */
#include <linux/audit.h>
#include <linux/backing-dev.h>
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/dnotify.h>
#include <linux/falloc.h>
#include <linux/fcntl.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/filelock.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/fsnotify.h>
#include <linux/mm.h>
#include <linux/mnt_idmapping.h>
#include <linux/module.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/personality.h>
#include <linux/rcupdate.h>
#include <linux/securebits.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/syscalls.h>
#include <linux/tty.h>
#include <linux/uaccess.h>

/* The file of the descriptor, if it has one; whether that has a `flush`, how
 * often it was called, and what it returned.
 */
struct closed {
  const struct file *file;
  unsigned int has_flush;
  unsigned int flushes;
  int returned;
} closed;

/* The address is right for what is there. */
#define IS_ALIGNED_RIGHT(place) \
  ((unsigned long)(place) % _Alignof(typeof(*(place))) == 0)
/* A whole object of this type is there. Only a predicate can say so. */
bool bedrock_is_object(const void *place, size_t size);
#define IS_OBJECT(place) \
  (bedrock_is_object(place, sizeof(*(place))) && IS_ALIGNED_RIGHT(place))

static bool are_apart(const void *one, unsigned long size, const void *other,
                      unsigned long other_size) {
  unsigned long start = (unsigned long)one;
  unsigned long other_start = (unsigned long)other;

  return other_start - start >= size && start - other_start >= other_size;
}

/* Stand-in for all else that is called. It may change any memory, but for what
 * is noted here, which is this file's own.
 */
int elsewhere(const struct file *file, unsigned int has_flush,
              unsigned int flushes, int before);
int elsewhere(const struct file *file, unsigned int has_flush,
              unsigned int flushes, int before) {
  return 0;
}
bool elsewhere_then(const struct file *file, unsigned int has_flush,
                    unsigned int flushes, int before, int returned);
bool elsewhere_then(const struct file *file, unsigned int has_flush,
                    unsigned int flushes, int before, int returned) {
  return closed.file == file && closed.has_flush == has_flush &&
         closed.flushes == flushes && closed.returned == before;
}
#define ELSEWHERE \
  elsewhere(closed.file, closed.has_flush, closed.flushes, closed.returned)

/* file_ref_read, but that the count is read as any other memory is: the
 * reference that the descriptor had is ours, so no one else ends the file, and
 * that it has one is all that is asked.
 */
static __always_inline unsigned long references(const struct file *file) {
  unsigned long count = file->f_ref.refcnt.counter;

  return count >= FILE_REF_RELEASED ? 0 : count + 1;
}
#undef file_count
#define file_count(file) references(file)

/* Any file with a reference, which the descriptor had, or none. */
struct file *any_file(void);
struct file *any_file(void) { return NULL; }
bool any_file_then(struct file *returned);
bool any_file_then(struct file *returned) {
  return !returned ||
         (IS_ALIGNED_RIGHT(returned) && IS_ALIGNED_RIGHT(returned->f_op) &&
          file_count(returned) != 0 &&
          are_apart(returned, sizeof(*returned), &closed, sizeof(closed)) &&
          are_apart(returned->f_op, sizeof(*returned->f_op), &closed,
                    sizeof(closed)));
}
struct file *takes_file(unsigned int fd);
struct file *takes_file(unsigned int fd) {
  struct file *file;

  ELSEWHERE;
  file = any_file();
  closed.file = file;
  closed.has_flush = file && file->f_op->flush;
  return file;
}
void *any_memory(void);
void *any_memory(void) { return NULL; }

static __always_inline int flushes(const struct file *file) {
  if (file == closed.file) ++closed.flushes;
  closed.returned = ELSEWHERE;
  return closed.returned;
}

void puts_file(struct file *file);
void puts_file(struct file *file) { ELSEWHERE; }

#undef current
#define current ((struct task_struct *)any_memory())
/* What fs/internal.h declares. */
#define file_close_fd takes_file
#undef CHECK_DATA_CORRUPTION
#define CHECK_DATA_CORRUPTION(condition, ...) (condition)
#undef VFS_WARN_ON_ONCE
#define VFS_WARN_ON_ONCE(condition) ((void)0)
/* A call alone, not where it is asked whether there is one. */
#define flush(file, id) flush ? flushes(file) : -EIO
#define dnotify_flush(file, id) ((void)ELSEWHERE)
#define locks_remove_posix(file, id) ((void)ELSEWHERE)
#define fput_close puts_file
#define fput_close_sync puts_file

#include "open.c"

static __always_inline int not_restarted(int error) {
  return error == -ERESTARTSYS || error == -ERESTARTNOINTR ||
                 error == -ERESTARTNOHAND || error == -ERESTART_RESTARTBLOCK
             ? -EINTR
             : error;
}
#define CLOSES(name, holds)    \
  bool name(unsigned int fd);  \
  bool name(unsigned int fd) { \
    long got;                  \
                               \
    closed.file = NULL;        \
    closed.has_flush = 0;      \
    closed.flushes = 0;        \
    closed.returned = 0;       \
    got = __do_sys_close(fd);  \
    return holds;              \
  }
/* A close of a file with a `flush` calls it once and returns its answer,
 * whatever number of references to the file there are.
 */
CLOSES(close_tells_what_flush_does,
       !closed.has_flush ||
           (closed.flushes == 1 && got == not_restarted(closed.returned)))

/* An allocation of the kernel's, in its half of the addresses. */
static bool is_allocated(const void *memory) {
  return (unsigned long)memory >= 0xfful << 56 &&
         (unsigned long)memory < -1ul << PAGE_SHIFT;
}

/* Owed by alloc_file, and by who gives a file its operations. */
bool is_open(struct file *file, const struct file_operations *operations,
             bool is_found);
bool is_open(struct file *file, const struct file_operations *operations,
             bool is_found) {
  return IS_OBJECT(file) && IS_OBJECT(operations) &&
         IS_ALIGNED_RIGHT(&closed) && is_allocated(file) &&
         is_allocated(operations) && is_allocated(&closed) &&
         are_apart(file, sizeof(*file), operations, sizeof(*operations)) &&
         are_apart(file, sizeof(*file), &closed, sizeof(closed)) &&
         are_apart(operations, sizeof(*operations), &closed, sizeof(closed));
}

/* What is taken for granted holds of a file that alloc_file has made, which has
 * one reference, and where there is no file.
 */
bool granted_of_a_close(struct file *file,
                        const struct file_operations *operations,
                        bool is_found);
bool granted_of_a_close(struct file *file,
                        const struct file_operations *operations,
                        bool is_found) {
  file->f_op = operations;
  file_ref_init(&file->f_ref, 1);
  closed.file = file;
  return any_file_then(is_found ? file : NULL) &&
         elsewhere_then(closed.file, closed.has_flush, closed.flushes,
                        closed.returned, 0);
}

/* Each a little wrong, to see that the prover finds it. */
CLOSES(close_does_not_flush, !closed.has_flush || closed.flushes == 0)
CLOSES(close_tells_it_as_it_is, !closed.has_flush || got == closed.returned)
CLOSES(close_tells_nothing, !closed.has_flush || got == 0)

/* All that the proofs come to, to compare one kernel's with another's. */
bool every_claim(unsigned int fd, struct file *file,
                 const struct file_operations *operations);
bool every_claim(unsigned int fd, struct file *file,
                 const struct file_operations *operations) {
  return close_tells_what_flush_does(fd) && any_file_then(file) &&
         elsewhere_then(file, 1, 1, 0, 0) && is_open(file, operations, true) &&
         granted_of_a_close(file, operations, true);
}
