// SPDX-License-Identifier: GPL-2.0-only
/* What FUSE_DEV_IOC_BACKING_OPEN returns: claims for the prover of bedrock
 * about fuse_backing_open. This is compiled as a file of the kernel's fs/fuse
 * and is in no program of fusewire.
 */
#include <linux/backing-file.h>
#include <linux/cred.h>
#include <linux/dax.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/splice.h>

#include "fuse_i.h"

/* Linux 7.4 has backing files of other types, and ids that the daemon gives. */
#if FUSE_KERNEL_MINOR_VERSION >= 47
#include <linux/rhashtable.h>

#include "dev.h"
#define HAS_OWN_IDS(fc) ((fc)->backing_id_64)
#define IS_PATH(backing) ((backing)->type == FUSE_BACKING_PATH)
#else
#define HAS_OWN_IDS(fc) false
#define IS_PATH(backing) true
#endif

/* The conn that is asked for an id, the object that it has made for that, and
 * whether capable has said that the caller has CAP_SYS_ADMIN.
 */
struct asked {
  const struct fuse_conn *fc;
  const struct fuse_backing *made;
  unsigned int is_admin;
} asked;

#define PASSES ((bool)asked.fc->passthrough)
#define MADE_PATH (asked.made && IS_PATH(asked.made))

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

/* Stand-in for all that is not in backing.c, and for what other threads do
 * meanwhile. It may change any memory, but for this: passthrough may be turned
 * on and is never turned off, the daemon's INIT has asked for no ids of its own
 * (FUSE_PASSTHROUGH_V2), and the object that is given to nobody yet keeps its
 * type. Each of the three is owed: no claim here shows it.
 */
int elsewhere(const struct fuse_conn *fc, const struct fuse_backing *made,
              bool passes, unsigned int is_admin, bool is_path);
int elsewhere(const struct fuse_conn *fc, const struct fuse_backing *made,
              bool passes, unsigned int is_admin, bool is_path) {
  return 0;
}
bool elsewhere_then(const struct fuse_conn *fc, const struct fuse_backing *made,
                    bool passes, unsigned int is_admin, bool is_path,
                    int returned);
bool elsewhere_then(const struct fuse_conn *fc, const struct fuse_backing *made,
                    bool passes, unsigned int is_admin, bool is_path,
                    int returned) {
  return asked.fc == fc && asked.made == made && asked.is_admin == is_admin &&
         (!passes || PASSES) && !HAS_OWN_IDS(fc) && MADE_PATH == is_path;
}
/* Before, it is proven that backing.c has left the daemon's choice alone. */
bool elsewhere_first(const struct fuse_conn *fc,
                     const struct fuse_backing *made, bool passes,
                     unsigned int is_admin, bool is_path);
bool elsewhere_first(const struct fuse_conn *fc,
                     const struct fuse_backing *made, bool passes,
                     unsigned int is_admin, bool is_path) {
  return !HAS_OWN_IDS(fc);
}
#define ELSEWHERE \
  elsewhere(asked.fc, asked.made, PASSES, asked.is_admin, MADE_PATH)

/* Stand-in for the allocator: nothing, or memory of its own. */
void *allocates(void);
void *allocates(void) { return NULL; }
bool allocates_then(const void *returned);
bool allocates_then(const void *returned) {
  return !returned ||
         (!IS_ERR(returned) &&
          IS_ALIGNED_RIGHT((const struct fuse_backing *)returned) &&
          are_apart(returned, sizeof(struct fuse_backing), asked.fc,
                    sizeof(*asked.fc)) &&
          are_apart(returned, sizeof(struct fuse_backing), &asked,
                    sizeof(asked)));
}
static __always_inline void *makes(void) {
  ELSEWHERE;
  asked.made = allocates();
  return (void *)asked.made;
}

static __always_inline bool asks_capable(int capability) {
  bool is_capable = ELSEWHERE != 0;

  if (is_capable && capability == CAP_SYS_ADMIN) asked.is_admin = 1;
  return is_capable;
}

/* Stand-in for idr_alloc_cyclic: an id from `start` on, or an error. That is
 * owed of lib/idr.c. What it is given is proven: any id from 1 on, for an
 * object of the type PATH.
 */
int gives_id(int start, int end, bool is_path);
int gives_id(int start, int end, bool is_path) { return -ENOMEM; }
bool gives_id_first(int start, int end, bool is_path);
bool gives_id_first(int start, int end, bool is_path) {
  return start == 1 && end == 0 && is_path;
}
bool gives_id_then(int start, int end, bool is_path, int returned);
bool gives_id_then(int start, int end, bool is_path, int returned) {
  return returned >= start || returned < 0;
}

/* With an id the object is no longer ours: a FUSE_DEV_IOC_BACKING_CLOSE of
 * another thread may free it before the id is returned.
 */
static __always_inline int publishes(const void *memory, int start, int end) {
  int id;

  ELSEWHERE;
  id = gives_id(start, end, asked.made == memory && MADE_PATH);
  if (id >= 0) asked.made = NULL;
  return id;
}

/* Any file, or none. */
void *any_memory(void);
void *any_memory(void) { return NULL; }
static __always_inline void *finds(void) {
  ELSEWHERE;
  return any_memory();
}

#undef WARN_ON
#define WARN_ON(condition) ((void)(condition), false)
#undef WARN_ON_ONCE
#define WARN_ON_ONCE(condition) ((void)(condition))
#undef pr_debug
#define pr_debug(...) ((void)ELSEWHERE)
#define capable(capability) asks_capable(capability)
#define fget_raw(fd) ((struct file *)finds())
#define fput(file) ((void)ELSEWHERE)
#undef get_current_cred
#define get_current_cred() ((struct cred *)finds())
#define idr_alloc_cyclic(idr, memory, start, end, flags) \
  publishes(memory, start, end)
#define idr_preload(flags) ((void)ELSEWHERE)
#undef idr_preload_end
#define idr_preload_end() ((void)ELSEWHERE)
#define kfree(memory) ((void)ELSEWHERE)
#undef kfree_rcu
#define kfree_rcu(...) ((void)ELSEWHERE)
#undef kmalloc
#define kmalloc(...) makes()
#undef kmalloc_obj
#define kmalloc_obj(...) makes()
#undef kzalloc_obj
#define kzalloc_obj(...) makes()
#define path_get(path) ((void)ELSEWHERE)
#define path_put(path) ((void)ELSEWHERE)
#define prepare_creds() ((struct cred *)finds())
#undef put_cred
#define put_cred(cred) ((void)ELSEWHERE)
#define refcount_dec_and_test(count) (ELSEWHERE != 0)
#define refcount_inc_not_zero(count) (ELSEWHERE != 0)
#define refcount_set(count, number) ((void)ELSEWHERE)
#define spin_lock(lock) ((void)ELSEWHERE)
#define spin_unlock(lock) ((void)ELSEWHERE)

#if FUSE_KERNEL_MINOR_VERSION >= 47
/* As in a kernel whose DAX devices can be a backing file. */
#undef IS_REACHABLE
#define IS_REACHABLE(option) 1
struct dax_device *finds_dax(struct file *file);
struct dax_device *finds_dax(struct file *file) { return finds(); }
#define fs_dax_get(...) ELSEWHERE
#define fs_put_dax(...) ((void)ELSEWHERE)
#define fsdev_dax_from_file finds_dax
#define fuse_ext_map_destroy(backing) ((void)ELSEWHERE)
#define put_dax(device) ((void)ELSEWHERE)
/* The file of a descriptor, and that it is put at the end. */
DEFINE_CLASS(found, struct fd, (void)ELSEWHERE,
             (struct fd){(unsigned long)finds()}, int fd)
#define class_fd_raw_constructor class_found_constructor
#define class_fd_raw_destructor class_found_destructor
#define class_fd_raw_t class_found_t
#endif

#include "backing.c"

/* What the allocator promises, and the daemon's INIT. Owed by its one caller,
 * fuse_dev_ioctl_backing_open.
 */
bool is_asked(struct fuse_conn *fc, struct fuse_backing_map *map);
bool is_asked(struct fuse_conn *fc, struct fuse_backing_map *map) {
  return IS_ALIGNED_RIGHT(fc) && IS_ALIGNED_RIGHT(map) &&
         IS_ALIGNED_RIGHT(&asked) &&
         are_apart(fc, sizeof(*fc), &asked, sizeof(asked)) && !HAS_OWN_IDS(fc);
}

/* A claim: `holds` is true of the `id` that fuse_backing_open returns. */
#define GIVES(name, holds)                                        \
  bool name(struct fuse_conn *fc, struct fuse_backing_map *map);  \
  bool name(struct fuse_conn *fc, struct fuse_backing_map *map) { \
    int id;                                                       \
                                                                  \
    asked.fc = fc;                                                \
    asked.made = NULL;                                            \
    asked.is_admin = 0;                                           \
    id = fuse_backing_open(fc, map);                              \
    return holds;                                                 \
  }

/* An id is 1 or more, and anything else is an error. */
GIVES(backing_open_gives_no_zero, id != 0)
/* Only a conn with passthrough gives an id, and only to CAP_SYS_ADMIN. */
GIVES(backing_open_asks_for_admin,
      id < 0 || (fc->passthrough && asked.is_admin))

/* An allocation of the kernel's, in its half of the addresses. */
static bool is_allocated(const void *memory) {
  return (unsigned long)memory >= 0xfful << 56 &&
         (unsigned long)memory < -1ul << PAGE_SHIFT;
}

/* Owed by the allocators of the two. */
bool are_allocations(struct fuse_conn *fc, struct fuse_backing *made,
                     bool is_made, unsigned int is_admin);
bool are_allocations(struct fuse_conn *fc, struct fuse_backing *made,
                     bool is_made, unsigned int is_admin) {
  return IS_OBJECT(fc) && IS_OBJECT(made) && IS_ALIGNED_RIGHT(&asked) &&
         is_allocated(fc) && is_allocated(made) && is_allocated(&asked) &&
         are_apart(fc, sizeof(*fc), made, sizeof(*made)) &&
         are_apart(fc, sizeof(*fc), &asked, sizeof(asked)) &&
         are_apart(made, sizeof(*made), &asked, sizeof(asked)) &&
         !HAS_OWN_IDS(fc);
}

/* What is taken for granted holds of each conn whose daemon asked for no ids of
 * its own: with passthrough and without, before the object is made and after.
 */
bool granted_of_a_conn(struct fuse_conn *fc, struct fuse_backing *made,
                       bool is_made, unsigned int is_admin);
bool granted_of_a_conn(struct fuse_conn *fc, struct fuse_backing *made,
                       bool is_made, unsigned int is_admin) {
  asked.fc = fc;
  asked.made = is_made ? made : NULL;
  asked.is_admin = is_admin;
  return is_asked(fc, NULL) && allocates_then(asked.made) &&
         elsewhere_then(fc, asked.made, PASSES, is_admin, MADE_PATH, 0);
}

/* Each a little wrong, to see that the prover finds it. */
GIVES(backing_open_gives_no_one, id != 1)
GIVES(backing_open_gives_no_id, id < 0)
GIVES(backing_open_asks_for_no_admin,
      id < 0 || (fc->passthrough && !asked.is_admin))
GIVES(backing_open_asks_for_no_passthrough, id < 0 || !fc->passthrough)
bool gives_id_from_zero(int start, int end, bool is_path);
bool gives_id_from_zero(int start, int end, bool is_path) { return start == 0; }
bool gives_id_of_another_type(int start, int end, bool is_path);
bool gives_id_of_another_type(int start, int end, bool is_path) {
  return !is_path;
}

/* All that the proofs come to, to compare one kernel's with another's. */
bool every_claim(struct fuse_conn *fc, struct fuse_backing_map *map,
                 struct fuse_backing *made);
bool every_claim(struct fuse_conn *fc, struct fuse_backing_map *map,
                 struct fuse_backing *made) {
  return is_asked(fc, map) && backing_open_gives_no_zero(fc, map) &&
         backing_open_asks_for_admin(fc, map) && gives_id_first(1, 0, true) &&
         gives_id_then(1, 0, true, 1) && allocates_then(made) &&
         elsewhere_then(fc, made, true, 1, true, 0) &&
         are_allocations(fc, made, true, 1) &&
         granted_of_a_conn(fc, made, true, 1);
}
