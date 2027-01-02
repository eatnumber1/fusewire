// SPDX-License-Identifier: GPL-2.0-only
/* That two functions which the release of a file calls leave its args as they
 * are, for which fuse_file_put.c has stand-ins: claims for the prover of
 * bedrock about fuse_passthrough_release and fuse_file_io_release. This is
 * compiled as a file of the kernel's fs/fuse and is in no program of fusewire.
 */
#include <linux/backing-file.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/splice.h>
#include <linux/wait.h>

/* Under the inode's lock nobody else has part in these. */
#undef xchg
#define xchg(place, value)           \
  ({                                 \
    __auto_type place_ = (place);    \
    __auto_type before_ = *(place_); \
                                     \
    *place_ = (value);               \
    before_;                         \
  })
#undef clear_bit
#define clear_bit(number, place) ((void)(*(place) &= ~(1ul << (number))))

#include "fuse_i.h"

/* The file that is released, and the args that it had. */
struct released {
  const struct fuse_file *file;
  const void *args;
} released;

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

/* The file has these args still, and a request for no argument of an answer is
 * one still.
 */
static bool has_kept(const struct fuse_file *file, const void *args) {
  return file->args == args &&
         (!args || (file->args->release_args.args.out_numargs == 0 &&
                    !file->args->release_args.args.out_argvar));
}

/* Stand-in for what the two call. The prover takes it for a function that may
 * change any memory, but for the args of this file: no lock, wait queue, cred
 * or other file is in them, and they are the file's own. Before, that is
 * proven.
 */
int elsewhere(const struct fuse_file *file, const void *args);
int elsewhere(const struct fuse_file *file, const void *args) { return 0; }
bool elsewhere_first(const struct fuse_file *file, const void *args);
bool elsewhere_first(const struct fuse_file *file, const void *args) {
  return has_kept(file, args);
}
bool elsewhere_then(const struct fuse_file *file, const void *args,
                    int returned);
bool elsewhere_then(const struct fuse_file *file, const void *args,
                    int returned) {
  return released.file == file && released.args == args && has_kept(file, args);
}

#define ELSEWHERE ((void)elsewhere(released.file, released.args))
#undef WARN_ON
#define WARN_ON(condition) ((void)(condition))
#undef wake_up
#define wake_up(queue) ELSEWHERE
#undef pr_debug
#define pr_debug(...) ELSEWHERE
#define spin_lock(lock) ELSEWHERE
#define spin_unlock(lock) ELSEWHERE
#define fput(file) ELSEWHERE
#define put_cred(cred) ELSEWHERE

#include "passthrough.c"
/* After the source that has it. */
#define fuse_backing_put(backing) ELSEWHERE
#include "iomode.c"

/* What the allocators promise: the file, its args and the inode are no part of
 * each other. A file may have no args, and there may be no inode. Owed by the
 * callers: fuse_file_put, fuse_prepare_release and fuse_file_passthrough_open.
 */
bool parts_are_apart(struct fuse_file *file, struct inode *inode);
bool parts_are_apart(struct fuse_file *file, struct inode *inode) {
  const struct fuse_inode *fi = inode ? get_fuse_inode(inode) : NULL;
  const void *args = file->args;

  return IS_ALIGNED_RIGHT(file) && IS_ALIGNED_RIGHT(file->args) &&
         IS_ALIGNED_RIGHT(&released) &&
         are_apart(file, sizeof(*file), &released, sizeof(released)) &&
         (!args || (are_apart(args, sizeof(*file->args), file, sizeof(*file)) &&
                    are_apart(args, sizeof(*file->args), &released,
                              sizeof(released)))) &&
         (!fi || (are_apart(fi, sizeof(*fi), file, sizeof(*file)) &&
                  are_apart(fi, sizeof(*fi), &released, sizeof(released)))) &&
         (!fi || !args ||
          are_apart(fi, sizeof(*fi), args, sizeof(*file->args)));
}

/* A claim: if the args ask for no argument of an answer, `call` leaves them,
 * and `more` holds too.
 */
#define LEAVES(name, call, more)                           \
  bool name(struct fuse_file *file, struct inode *inode);  \
  bool name(struct fuse_file *file, struct inode *inode) { \
    const void *args = file->args;                         \
    unsigned int mode = file->iomode;                      \
    const void *cred = file->cred;                         \
                                                           \
    (void)mode;                                            \
    (void)cred;                                            \
    if (!has_kept(file, args)) return true;                \
    released.file = file;                                  \
    released.args = args;                                  \
    call;                                                  \
    return has_kept(file, args) && (more);                 \
  }

/* fuse_file_put calls it if there is an inode. */
#define IO_RELEASE \
  if (inode) fuse_file_io_release(file, inode)
LEAVES(io_release_leaves_args, IO_RELEASE, true)
LEAVES(passthrough_release_leaves_args, fuse_passthrough_release(file, NULL),
       true)

/* An allocation of the kernel's, in its half of the addresses. */
static bool is_allocated(const void *memory) {
  return (unsigned long)memory >= 0xfful << 56 &&
         (unsigned long)memory < -1ul << PAGE_SHIFT;
}

/* Owed by the allocators of the three, such as fuse_file_alloc. */
bool are_allocations(struct fuse_file *file, union fuse_file_args *args,
                     struct fuse_inode *fi, bool has_args, bool has_inode);
bool are_allocations(struct fuse_file *file, union fuse_file_args *args,
                     struct fuse_inode *fi, bool has_args, bool has_inode) {
  return IS_OBJECT(file) && IS_OBJECT(args) && IS_OBJECT(fi) &&
         IS_ALIGNED_RIGHT(&released) && is_allocated(file) &&
         is_allocated(args) && is_allocated(fi) && is_allocated(&released) &&
         are_apart(file, sizeof(*file), args, sizeof(*args)) &&
         are_apart(file, sizeof(*file), fi, sizeof(*fi)) &&
         are_apart(fi, sizeof(*fi), args, sizeof(*args)) &&
         are_apart(&released, sizeof(released), file, sizeof(*file)) &&
         are_apart(&released, sizeof(released), fi, sizeof(*fi)) &&
         are_apart(&released, sizeof(released), args, sizeof(*args));
}

/* What is taken for granted holds of each file that a kernel releases: with the
 * args that fuse_prepare_release fills in, without, as where the daemon has no
 * open, and without an inode, as where fuse_create_open fails.
 */
bool granted_of_a_release(struct fuse_file *file, union fuse_file_args *args,
                          struct fuse_inode *fi, bool has_args, bool has_inode);
bool granted_of_a_release(struct fuse_file *file, union fuse_file_args *args,
                          struct fuse_inode *fi, bool has_args,
                          bool has_inode) {
  file->args = has_args ? args : NULL;
  memset(args, 0, sizeof(*args));
  args->release_args.args.in_numargs = 1;
  released.file = file;
  released.args = file->args;
  return parts_are_apart(file, has_inode ? &fi->inode : NULL) &&
         elsewhere_then(file, file->args, 0);
}

/* Each a little wrong, to see that the prover finds it. */
LEAVES(io_release_leaves_mode, IO_RELEASE, file->iomode == mode)
LEAVES(passthrough_release_leaves_cred, fuse_passthrough_release(file, NULL),
       file->cred == cred)

/* All that the proofs come to, to compare one kernel's with another's. */
bool every_claim(struct fuse_file *file, struct inode *inode,
                 union fuse_file_args *args, struct fuse_inode *fi);
bool every_claim(struct fuse_file *file, struct inode *inode,
                 union fuse_file_args *args, struct fuse_inode *fi) {
  return parts_are_apart(file, inode) && io_release_leaves_args(file, inode) &&
         passthrough_release_leaves_args(file, inode) &&
         elsewhere_first(file, NULL) && elsewhere_then(file, NULL, 0) &&
         are_allocations(file, args, fi, true, true) &&
         granted_of_a_release(file, args, fi, true, true);
}
