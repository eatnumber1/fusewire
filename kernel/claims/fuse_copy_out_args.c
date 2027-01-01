// SPDX-License-Identifier: GPL-2.0-only
/* What the rows of fuse_copy_out_args in kernel/extract/table.txt say, as
 * claims for the prover of bedrock (README.md, "What the kernel does"). This is
 * compiled as a file of the kernel's fs/fuse and is in no program of fusewire.
 */
#include "dev.c"

/* The parameters are those of fuse_copy_out_args. */
#define CLAIM(name)                                                   \
  bool name(struct fuse_copy_state *my_cs, struct fuse_args *my_args, \
            unsigned int my_nbytes);                                  \
  bool name(struct fuse_copy_state *my_cs, struct fuse_args *my_args, \
            unsigned int my_nbytes)

/* How many bytes of arguments the daemon wrote: no more than a name for what
 * the claims about the copy say of it.
 */
unsigned int bytes_left;

/* What the copy answers. */
int copied;

/* The address is right for what is there. */
#define IS_ALIGNED_RIGHT(place) \
  ((unsigned long)(place) % _Alignof(typeof(*(place))) == 0)
/* An object of this type is there. Only a predicate can say so. */
bool bedrock_has_object(const void *place, size_t size);
#define HAS_OBJECT(place) \
  (bedrock_has_object(place, sizeof(*(place))) && IS_ALIGNED_RIGHT(place))

/* What every sender has to see to: no more arguments than there is room for,
 * and a last one where it may be shorter. Nothing else is taken for granted but
 * that bytes_left is no part of them, and that the copy state and the args are
 * there. Owed by its callers, fuse_dev_do_write and fuse_uring_copy_from_ring.
 *
 * Also taken for granted: the args outlive the copy. That is false
 * - after a RESEND, before 6.18.51 and 7.2.3: //fusewire:no_resend_test.
 * - if a mounter is killed in FUSE_DEV_IOC_SYNC_INIT, in 6.18.25 to 6.18.49,
 *   7.0.2 to 7.0.14, 7.1 and 7.2 to 7.2.2. SyncInitIsSafe is false for them
 *   (fusewire/kernel_ring.h). No test shows that fusewire sees to it.
 */
CLAIM(args_are_there) {
  unsigned long args = (unsigned long)my_args;
  unsigned long left = (unsigned long)&bytes_left;

  return HAS_OBJECT(my_cs) && HAS_OBJECT(my_args) &&
         IS_ALIGNED_RIGHT(&bytes_left) && IS_ALIGNED_RIGHT(&copied) &&
         left - args >= sizeof(*my_args) && args - left >= sizeof(bytes_left) &&
         my_args->out_numargs <= ARRAY_SIZE(my_args->out_args) &&
         (!my_args->out_argvar || my_args->out_numargs > 0);
}

static_assert(ARRAY_SIZE(((struct fuse_args *)0)->out_args) == 2);

static unsigned int sum_to(const struct fuse_arg *args, unsigned int n) {
  return (n > 0 ? args[0].size : 0) + (n > 1 ? args[1].size : 0);
}

static unsigned int header_of(const struct fuse_copy_state *cs) {
  return cs->is_uring ? 0 : sizeof(struct fuse_out_header);
}

static unsigned int last_of(const struct fuse_args *args) {
  return args->out_args[args->out_numargs - 1].size;
}

/* A claim: if `if_`, fuse_copy_out_args returns `answer`. In `if_`, `all` is
 * reqsize, `var` is out_argvar and `last` is the size of lastarg.
 *
 * name_so_far is what holds at each turn of the loop of fuse_len_args: what it
 * has added up, and that `if_` still holds.
 */
#define ROW(name, if_, answer)                                              \
  static bool name##_if(const struct fuse_copy_state *my_cs,                \
                        const struct fuse_args *my_args,                    \
                        unsigned int my_nbytes) {                           \
    unsigned int all =                                                      \
        header_of(my_cs) + sum_to(my_args->out_args, my_args->out_numargs); \
    bool var = my_args->out_argvar;                                         \
    unsigned int last = var ? last_of(my_args) : 0;                         \
    unsigned int left = my_nbytes - header_of(my_cs);                       \
                                                                            \
    (void)last;                                                             \
    (void)left;                                                             \
    return if_;                                                             \
  }                                                                         \
  bool name##_so_far(unsigned int numargs, struct fuse_arg *args,           \
                     unsigned int nbytes, unsigned int i,                   \
                     unsigned int reqsize, struct fuse_copy_state *my_cs,   \
                     struct fuse_args *my_args, unsigned int my_nbytes);    \
  bool name##_so_far(unsigned int numargs, struct fuse_arg *args,           \
                     unsigned int nbytes, unsigned int i,                   \
                     unsigned int reqsize, struct fuse_copy_state *my_cs,   \
                     struct fuse_args *my_args, unsigned int my_nbytes) {   \
    return args_are_there(my_cs, my_args, my_nbytes) &&                     \
           name##_if(my_cs, my_args, my_nbytes) &&                          \
           args == my_args->out_args && numargs == my_args->out_numargs &&  \
           reqsize == header_of(my_cs) && i <= numargs &&                   \
           nbytes == sum_to(args, i);                                       \
  }                                                                         \
  CLAIM(name) {                                                             \
    return !name##_if(my_cs, my_args, my_nbytes) ||                         \
           fuse_copy_out_args(my_cs, my_args, my_nbytes) == (answer);       \
  }

/* reply#1 */
ROW(wrong_length, all < my_nbytes || (all > my_nbytes && !var), -EINVAL)
/* reply#3, which reply#2 is only the way to */
ROW(too_short, all > my_nbytes && var && all - my_nbytes > last, -EINVAL)
/* Where they say "else goes on": the copy is asked for all bytes that the
 * daemon wrote, no more and no less, and gives the answer.
 */
ROW(goes_on_whole, all == my_nbytes && left == bytes_left, copied)
ROW(goes_on_short_of_one,
    all > my_nbytes && var && my_args->out_numargs == 1 &&
        all - my_nbytes <= last && left == bytes_left,
    copied)
ROW(goes_on_short_of_two,
    all > my_nbytes && var && my_args->out_numargs == 2 &&
        all - my_nbytes <= last && left == bytes_left,
    copied)

/* Each a little wrong, to see that the prover finds it. */
ROW(wrong_length_but_equal, all <= my_nbytes || (all > my_nbytes && !var),
    -EINVAL)
ROW(wrong_length_but_eio, all < my_nbytes || (all > my_nbytes && !var), -EIO)
ROW(too_short_but_equal, all > my_nbytes && var && all - my_nbytes >= last,
    -EINVAL)
ROW(goes_on_but_too_short,
    all > my_nbytes && var && my_args->out_numargs == 1 && left == bytes_left,
    copied)

/* What fuse_copy_args is called with, and that it gives `copied`. */
bool takes_all(struct fuse_copy_state *cs, unsigned int numargs,
               unsigned int argpages, struct fuse_arg *args, int zeroing);
bool takes_all(struct fuse_copy_state *cs, unsigned int numargs,
               unsigned int argpages, struct fuse_arg *args, int zeroing) {
  return numargs <= 2 && sum_to(args, numargs) == bytes_left;
}

bool gives_copied(struct fuse_copy_state *cs, unsigned int numargs,
                  unsigned int argpages, struct fuse_arg *args, int zeroing,
                  int err);
bool gives_copied(struct fuse_copy_state *cs, unsigned int numargs,
                  unsigned int argpages, struct fuse_arg *args, int zeroing,
                  int err) {
  return err == copied;
}

/* All that the proofs come to, to compare one kernel's with another's. */
#define BOTH(name)                    \
  (name(my_cs, my_args, my_nbytes) && \
   name##_so_far(0, NULL, 0, 0, 0, my_cs, my_args, my_nbytes))
CLAIM(every_claim) {
  return BOTH(wrong_length) && BOTH(too_short) && BOTH(goes_on_whole) &&
         BOTH(goes_on_short_of_one) && BOTH(goes_on_short_of_two) &&
         takes_all(my_cs, 0, 0, NULL, 0) &&
         gives_copied(my_cs, 0, 0, NULL, 0, 0);
}
