// SPDX-License-Identifier: GPL-2.0-only
/* That a file's last request asks for no argument of an answer: claims for the
 * prover of bedrock about fuse_prepare_release, which fills it in, and
 * fuse_file_put, which sends it. This is compiled as a file of the kernel's
 * fs/fuse and is in no program of fusewire.
 *
 * Two things are left to prove: that the last reference is dropped after the
 * one (drops_then), and that fuse_passthrough_release and fuse_file_io_release,
 * for which stand-ins are here, leave the args as they are.
 */
#include "fuse_i.h"
#if __has_include("dev.h")
#include "dev.h"
#endif
/* All that file.c includes, before some names of it mean something else. */
#include <linux/falloc.h>
#include <linux/filelock.h>
#include <linux/fs.h>
#include <linux/iomap.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/splice.h>
#include <linux/swap.h>
#include <linux/task_io_accounting_ops.h>
#include <linux/uio.h>

/* The address is right for what is there. */
#define IS_ALIGNED_RIGHT(place) \
  ((unsigned long)(place) % _Alignof(typeof(*(place))) == 0)
/* A whole object of this type is there. Only a predicate can say so. */
bool bedrock_is_object(const void *place, size_t size);
#define IS_OBJECT(place) \
  (bedrock_is_object(place, sizeof(*(place))) && IS_ALIGNED_RIGHT(place))

static bool asks_for_none(const struct fuse_args *args) {
  return args->out_numargs == 0 && !args->out_argvar;
}

/* `file` has `args`, a fuse_release_args at its begin, or none. */
static bool has_ready(const struct fuse_file *file, const void *args) {
  return file->args == args &&
         (!args || asks_for_none(&file->args->release_args.args));
}

/* Stand-ins for what the two functions call. The prover takes each for a
 * function that may change any memory and return anything, but for what its
 * `_then` says of this file. Before, its `_first` is proven. They are true as
 * the file's args are its own, and nobody else uses a file that is released.
 */
#define STAND_IN(type, name)                                              \
  type name(const struct fuse_file *file, const void *args);              \
  type name(const struct fuse_file *file, const void *args) { return 0; } \
  bool name##_first(const struct fuse_file *file, const void *args);      \
  bool name##_then(const struct fuse_file *file, const void *args,        \
                   type returned);                                        \
  bool name##_first(const struct fuse_file *file, const void *args)

/* A lock, a tree, a wait queue: nothing in them is the file's args. */
STAND_IN(int, elsewhere) { return file->args == args; }

static bool are_apart(const void *one, unsigned long size, const void *other,
                      unsigned long other_size) {
  unsigned long start = (unsigned long)one;
  unsigned long other_start = (unsigned long)other;

  return other_start - start >= size && start - other_start >= other_size;
}

/* Nor is what is beside the file in a list, where list_del writes: a part of
 * another file, of the inode, or of this file if it is in no list.
 */
static bool is_linked_outside(const struct fuse_file *file) {
  const struct list_head *next = file->write_entry.next;
  const struct list_head *prev = file->write_entry.prev;

  return are_apart(next, sizeof(*next), &file->args, sizeof(file->args)) &&
         are_apart(prev, sizeof(*prev), &file->args, sizeof(file->args)) &&
         are_apart(next, sizeof(*next), file->args, sizeof(*file->args)) &&
         are_apart(prev, sizeof(*prev), file->args, sizeof(*file->args));
}

bool elsewhere_then(const struct fuse_file *file, const void *args,
                    int returned) {
  return file->args == args && is_linked_outside(file);
}

/* The inode's own state, when the args are ready. */
STAND_IN(struct inode *, of_inode) { return has_ready(file, args); }
bool of_inode_then(const struct fuse_file *file, const void *args,
                   struct inode *returned) {
  return has_ready(file, args);
}

/* A reference of the file is dropped: if it was the last one, the args are as
 * fuse_prepare_release left them.
 */
bool drops(const struct fuse_file *file);
bool drops(const struct fuse_file *file) { return true; }
bool drops_then(const struct fuse_file *file, bool returned);
bool drops_then(const struct fuse_file *file, bool returned) {
  return !returned || has_ready(file, file->args);
}

/* A request is sent. */
ssize_t sends(const struct fuse_args *args);
ssize_t sends(const struct fuse_args *args) { return 0; }
bool sends_first(const struct fuse_args *args);
bool sends_first(const struct fuse_args *args) { return asks_for_none(args); }

/* The file and its args, as the two functions name them. Where another function
 * of file.c has no such name, it is one of these, and nobody reads it.
 */
static const struct fuse_file *const ff;
static const void *const ra;
#define spin_lock(lock) ((void)(lock), (void)elsewhere(ff, ra))
#define spin_unlock(lock) ((void)(lock), (void)elsewhere(ff, ra))
#define rb_erase(node, root) ((void)elsewhere(ff, ra))
#undef wake_up_interruptible_all
#define wake_up_interruptible_all(queue) ((void)elsewhere(ff, ra))
#define fuse_passthrough_release(file, backing) ((void)elsewhere(ff, ra))
#define igrab(inode) of_inode(ff, ra)
#define fuse_file_io_release(file, inode) ((void)of_inode(ff, ra))
#define refcount_dec_and_test(count) drops(ff)
#define fuse_simple_request(mount, args) sends(args)
#define fuse_simple_background(mount, args, gfp) sends(args)

#include "file.c"

/* What the allocator promises: the args are not a part of the file. Owed by the
 * callers of fuse_prepare_release: fuse_file_release and fuse_sync_release.
 */
bool args_are_apart(struct fuse_inode *fi, struct fuse_file *file,
                    unsigned int flags, int opcode, bool sync);
bool args_are_apart(struct fuse_inode *fi, struct fuse_file *file,
                    unsigned int flags, int opcode, bool sync) {
  return IS_ALIGNED_RIGHT(file) && IS_ALIGNED_RIGHT(fi) &&
         IS_ALIGNED_RIGHT(file->args) &&
         are_apart(file, sizeof(*file), file->args, sizeof(*file->args));
}

/* The parameters are those of fuse_prepare_release. */
#define PREPARES(name)                                                         \
  bool name(struct fuse_inode *fi, struct fuse_file *file, unsigned int flags, \
            int opcode, bool sync);                                            \
  bool name(struct fuse_inode *fi, struct fuse_file *file, unsigned int flags, \
            int opcode, bool sync) {                                           \
    fuse_prepare_release(fi, file, flags, opcode, sync);                       \
    return !file->args || name##_if(&file->args->release_args.args);           \
  }

/* The parameters are those of fuse_file_put. What it claims is what each
 * request has to be that is sent.
 */
#define PUTS(name)                               \
  bool name(struct fuse_file *file, bool sync);  \
  bool name(struct fuse_file *file, bool sync) { \
    fuse_file_put(file, sync);                   \
    return true;                                 \
  }

static bool makes_ready_if(const struct fuse_args *args) {
  return asks_for_none(args);
}
PREPARES(makes_ready)
PUTS(sends_what_is_ready)

/* States that a kernel has, each in two: with the args, and without, as where
 * the daemon has no open. What is taken for granted has to hold in each.
 */
#define STATES                                                               \
  struct fuse_file *file, union fuse_file_args *args, struct fuse_inode *fi, \
      struct fuse_file *other, bool has_args

/* An allocation of the kernel's, in its half of the addresses. */
static bool is_allocated(const void *memory) {
  return (unsigned long)memory >= 0xfful << 56 &&
         (unsigned long)memory < -1ul << PAGE_SHIFT;
}

/* Owed by the allocators of the four, such as fuse_file_alloc. */
bool are_allocations(STATES);
bool are_allocations(STATES) {
  return IS_OBJECT(file) && IS_OBJECT(args) && IS_OBJECT(fi) &&
         IS_OBJECT(other) && is_allocated(file) && is_allocated(args) &&
         is_allocated(fi) && is_allocated(other) &&
         are_apart(file, sizeof(*file), args, sizeof(*args)) &&
         are_apart(file, sizeof(*file), fi, sizeof(*fi)) &&
         are_apart(file, sizeof(*file), other, sizeof(*other)) &&
         are_apart(args, sizeof(*args), fi, sizeof(*fi)) &&
         are_apart(args, sizeof(*args), other, sizeof(*other));
}

/* As fuse_file_alloc leaves a file, and as it stays if it is not for writing.
 */
static void is_alone(STATES) {
  file->args = has_args ? args : NULL;
  INIT_LIST_HEAD(&file->write_entry);
}

bool granted_of_a_file_that_is_in_no_list(STATES);
bool granted_of_a_file_that_is_in_no_list(STATES) {
  is_alone(file, args, fi, other, has_args);
  return elsewhere_then(file, file->args, 0) &&
         args_are_apart(fi, file, 0, 0, false);
}

/* As fuse_link_write_file leaves it, and another file before it. */
bool granted_of_a_file_that_is_in_the_list(STATES);
bool granted_of_a_file_that_is_in_the_list(STATES) {
  is_alone(file, args, fi, other, has_args);
  file->write_entry.next = &fi->write_files;
  file->write_entry.prev = &other->write_entry;
  return elsewhere_then(file, file->args, 0) &&
         args_are_apart(fi, file, 0, 0, false);
}

/* As list_del leaves it. */
bool granted_of_a_file_that_was_in_the_list(STATES);
bool granted_of_a_file_that_was_in_the_list(STATES) {
  is_alone(file, args, fi, other, has_args);
  file->write_entry.next = LIST_POISON1;
  file->write_entry.prev = LIST_POISON2;
  return elsewhere_then(file, file->args, 0);
}

/* As fuse_create_open has it if it fails: there is no inode. */
bool granted_of_a_file_without_an_inode(STATES);
bool granted_of_a_file_without_an_inode(STATES) {
  is_alone(file, args, fi, other, has_args);
  return args_are_apart(NULL, file, 0, FUSE_RELEASE, true);
}

/* As fuse_prepare_release leaves the args. The last reference finds them so,
 * and one that is not the last may find the answer to an open in them.
 */
bool granted_of_references(STATES);
bool granted_of_references(STATES) {
  is_alone(file, args, fi, other, has_args);
  if (!drops_then(file, false)) return false;
  memset(args, 0, sizeof(*args));
  args->release_args.args.in_numargs = 1;
  args->release_args.inode = &fi->inode;
  return drops_then(file, true) && of_inode_then(file, file->args, NULL) &&
         of_inode_then(file, file->args, &fi->inode);
}

/* Each a little wrong, to see that the prover finds it. */
static bool makes_ready_with_no_input_if(const struct fuse_args *args) {
  return asks_for_none(args) && args->in_numargs == 0;
}
PREPARES(makes_ready_with_no_input)

bool elsewhere_then_any_list(const struct fuse_file *file, const void *args,
                             int returned);
bool elsewhere_then_any_list(const struct fuse_file *file, const void *args,
                             int returned) {
  return file->args == args;
}

bool sends_with_no_input(const struct fuse_args *args);
bool sends_with_no_input(const struct fuse_args *args) {
  return asks_for_none(args) && args->in_numargs == 0;
}

/* All that the proofs come to, to compare one kernel's with another's. */
bool every_claim(STATES, unsigned int flags, int opcode, bool sync);
bool every_claim(STATES, unsigned int flags, int opcode, bool sync) {
  return args_are_apart(fi, file, flags, opcode, sync) &&
         makes_ready(fi, file, flags, opcode, sync) &&
         sends_what_is_ready(file, sync) && elsewhere_first(file, NULL) &&
         elsewhere_then(file, NULL, 0) && of_inode_first(file, NULL) &&
         of_inode_then(file, NULL, NULL) && drops_then(file, true) &&
         sends_first(NULL) &&
         are_allocations(file, args, fi, other, has_args) &&
         granted_of_a_file_that_is_in_no_list(file, args, fi, other,
                                              has_args) &&
         granted_of_a_file_that_is_in_the_list(file, args, fi, other,
                                               has_args) &&
         granted_of_a_file_that_was_in_the_list(file, args, fi, other,
                                                has_args) &&
         granted_of_a_file_without_an_inode(file, args, fi, other, has_args) &&
         granted_of_references(file, args, fi, other, has_args);
}
