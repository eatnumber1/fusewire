// SPDX-License-Identifier: GPL-2.0-only
/* That who takes a request from the table of a device, and is not its answer,
 * ends it: claims for the prover of bedrock about fuse_dev_end_requests, and
 * the two that give it what is in the tables, fuse_dev_release and the abort of
 * a connection. This is compiled as a file of the kernel's fs/fuse and is in no
 * program of fusewire.
 *
 * With kernel/claims/fuse_dev_do_write.c this says: a request that an answer
 * finds no more is ended, or about to be. What else takes one from a table is a
 * RESEND, which puts it in the queue again, and which fusewire never sends. A
 * comment with `Owed` says what is left to prove, and of whom.
 */
#include "dev_uring_i.h"
#if __has_include("dev.h")
#include "args.h"
#include "dev.h"
#define OWNER fuse_chan
#define OWNER_OF(fud) ((fud)->chan)
#else
#include "fuse_dev_i.h"
#include "fuse_i.h"
#define OWNER fuse_conn
#define OWNER_OF(fud) ((fud)->fc)
/* Up to Linux 7.1 the abort is fuse_abort_conn. Here it has the later name. */
void fuse_chan_abort(struct fuse_conn *fc);
#endif
#include <linux/file.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/pipe_fs_i.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/splice.h>
#include <linux/swap.h>
#include <linux/uio.h>

#include "fuse_trace.h"

/* The request, the device that it was given to, with its table and its owner,
 * and the number of its list in the table. Each is the address of an object of
 * which nothing is said, so it may be any, and it is in no memory that could
 * change. `to_end` stands for the variable of that name.
 */
extern struct fuse_req watched_place[];
extern struct fuse_dev device_place[];
extern struct OWNER owner_place[];
extern struct list_head table_place[];
extern char number_place[];
extern struct list_head to_end;
static __always_inline unsigned long number_of(const void *place) {
  return (unsigned long)place;
}
#define WATCHED ((struct fuse_req *)watched_place)
#define DEVICE ((struct fuse_dev *)device_place)
#define THE_OWNER ((struct OWNER *)owner_place)
#define TABLE ((struct list_head *)table_place)
enum { LISTS = FUSE_PQ_HASH_SIZE };
#define NUMBER ((unsigned int)number_of(number_place) % LISTS)

/* Where the request is, and what was done with it. */
struct watched {
  const struct list_head *in; /* the list that it is in */
  unsigned int times;         /* as often was it ended */
  unsigned int is_ahead;      /* the walk did not come to its device yet */
  unsigned int is_over;       /* the connection was over before */
} w;

/* Neither is a part of the other. This has no branches, which would be ways to
 * follow.
 */
static __always_inline int are_apart(const void *one, unsigned long size,
                                     const void *other,
                                     unsigned long other_size) {
  unsigned long start = (unsigned long)one;
  unsigned long other_start = (unsigned long)other;

  return (int)(start - other_start >= other_size) &
         (int)(other_start - start >= size);
}
#define ARE_APART(one, other) \
  are_apart(one, sizeof(*(one)), other, sizeof(*(other)))

/* Stand-in for what else is called, and for what other threads do meanwhile. It
 * may change any memory but what the claims know, which is in no memory of a
 * kernel's, and the address of the table. What it returns may be anything.
 *
 * Owed by who stores fuse_pqueue.processing: it stays until the device is
 * freed. Owed by who moves a request from list to list: it does so with the
 * lock of the device, which the two callers have from before they look until it
 * is theirs.
 */
#define KNOWN                                                            \
  const struct list_head *in, unsigned int times, unsigned int is_ahead, \
      unsigned int is_over
int elsewhere(KNOWN);
int elsewhere(KNOWN) { return 0; }
bool elsewhere_then(KNOWN, int returned);
bool elsewhere_then(KNOWN, int returned) {
  return (w.in == in) & (w.times == times) & (w.is_ahead == is_ahead) &
         (w.is_over == is_over) & (DEVICE->pq.processing == TABLE);
}
/* Nobody else has part in the list that is ended: it is a thread's own. */
static __always_inline int others(void) {
  struct list_head *next = to_end.next;
  int returned = elsewhere(w.in, w.times, w.is_ahead, w.is_over);

  to_end.next = next;
  return returned;
}
#define ELSEWHERE others()

/* The first of the list that is ended. What a list is: while the request is in
 * it, it is not empty, and the request is in it once. And each is in a request
 * of the kernel's, so none is at NULL or a part of what is known.
 */
static __always_inline int is_node(const struct list_head *node) {
  const struct fuse_req *req = container_of(node, struct fuse_req, list);

  return ((w.in != &to_end) | (node != &to_end)) &
         ((w.in == &to_end) | (node != &WATCHED->list)) &
         ((unsigned long)node >= PAGE_SIZE) &
         ((node == &to_end) | (ARE_APART(req, &w) & ARE_APART(req, &to_end)));
}
struct list_head *any_node(void);
struct list_head *any_node(void) { return NULL; }
bool any_node_then(const struct list_head *returned);
bool any_node_then(const struct list_head *returned) {
  return is_node(returned);
}
static __always_inline void removes(const struct list_head *entry) {
  if (entry == &WATCHED->list) w.in = NULL;
  to_end.next = any_node();
}
static __always_inline void ends(const struct fuse_req *req) {
  w.times += req == WATCHED;
  (void)ELSEWHERE;
}
static __always_inline void moves_all(const struct list_head *from,
                                      const struct list_head *to) {
  if (w.in == from) w.in = to;
  to_end.next = any_node();
}
static __always_inline void moves(const struct list_head *entry,
                                  const struct list_head *to) {
  if (entry == &WATCHED->list) w.in = to;
  to_end.next = any_node();
}

/* The next device or request of a walk, or NULL at its end. What a list is: as
 * long as the device is ahead, it is not at its end. And none is a part of what
 * is known, or of another.
 */
#define OF_STEP bool is_of_devices, unsigned int is_ahead, unsigned long size
static __always_inline int may_be_next(const void *next, unsigned long size,
                                       bool is_of_devices) {
  return are_apart(next, size, &w, sizeof(w)) &
         are_apart(next, size, &to_end, sizeof(to_end)) &
         are_apart(next, size, THE_OWNER, sizeof(*THE_OWNER)) &
         ((is_of_devices & (next == DEVICE)) |
          are_apart(next, size, DEVICE, sizeof(*DEVICE)));
}
void *steps(OF_STEP);
void *steps(OF_STEP) { return NULL; }
bool steps_then(OF_STEP, const void *returned);
bool steps_then(OF_STEP, const void *returned) {
  return ((!is_of_devices) | (!is_ahead) | (returned != NULL)) &
         may_be_next(returned, size, is_of_devices);
}
static __always_inline void *goes_on(bool is_of_devices, unsigned long size) {
  void *next = steps(is_of_devices, w.is_ahead, size);

  if (is_of_devices) w.is_ahead &= next != DEVICE;
  return next;
}

/* A call goes to a stand-in, and the function of that name stays as it is: in
 * front of its parameters, the first word is `struct`.
 */
#define SECOND(first, second, ...) second
#define CHOOSE(...) SECOND(__VA_ARGS__)
#define JOIN(one, other) one##other
#define WHEN_struct ~, DEFINES,
#define IF_CALLED(first, then) CHOOSE(JOIN(WHEN_, first), then, )
#define DEFINES(name, ...) name(__VA_ARGS__)
#define CHANGES(name, ...) ELSEWHERE
#define IS_DEVICE(name) (!__builtin_strcmp(#name, "fud"))
#define atomic_dec_and_test(count) (ELSEWHERE != 0)
#define cancel_delayed_work(work) ((void)ELSEWHERE)
#undef clear_bit
#define clear_bit(bit, flags) ((void)(*(flags) &= ~(1ul << (bit))))
#define end_polls(a) IF_CALLED(a, CHANGES)(end_polls, a)
#define flush_bg_queue(a) IF_CALLED(a, CHANGES)(flush_bg_queue, a)
#define forget_pending(a) IF_CALLED(a, CHANGES)(forget_pending, a)
#if __has_include("dev.h")
#define fuse_chan_abort(a, ...) \
  IF_CALLED(a, CHANGES)(fuse_chan_abort, a, __VA_ARGS__)
#else
#define fuse_abort_conn(a) IF_CALLED(a, CHANGES)(fuse_chan_abort, a)
#endif
#define fuse_chan_set_initialized(a, ...) \
  IF_CALLED(a, CHANGES)(fuse_chan_set_initialized, a, __VA_ARGS__)
#define fuse_conn_put(owner) ((void)ELSEWHERE)
#define fuse_dev_free(a) IF_CALLED(a, CHANGES)(fuse_dev_free, a)
#define fuse_dev_put(a) IF_CALLED(a, CHANGES)(fuse_dev_put, a)
#define fuse_dequeue_forget(a, ...) \
  IF_CALLED(a, NO_FORGET)(fuse_dequeue_forget, a, __VA_ARGS__)
#define NO_FORGET(name, ...) NULL
#define fuse_end_polls(a) IF_CALLED(a, CHANGES)(fuse_end_polls, a)
#define fuse_file_to_fud(file) DEVICE
#define fuse_request_end(a) IF_CALLED(a, ENDS)(fuse_request_end, a)
#define ENDS(name, req) ends(req)
#define fuse_set_initialized(a) IF_CALLED(a, CHANGES)(fuse_set_initialized, a)
#define fuse_uring_abort(owner) ((void)ELSEWHERE)
#undef kfree
#define kfree(pointer) ((void)(pointer))
#undef kill_fasync
#define kill_fasync(...) ((void)ELSEWHERE)
#define list_del(entry) ((void)0)
#define list_del_init(entry) removes(entry)
#define list_empty(head) ((head)->next == (head))
#undef list_for_each_entry
#define list_for_each_entry(entry, head, member)                         \
  for (entry = goes_on(IS_DEVICE(entry), sizeof(*entry)); entry != NULL; \
       entry = goes_on(IS_DEVICE(entry), sizeof(*entry)))
#undef list_for_each_entry_safe
#define list_for_each_entry_safe(entry, next, head, member)                \
  for (next = NULL, entry = goes_on(false, sizeof(*entry)); entry != NULL; \
       entry = goes_on(false, sizeof(*entry)))
#define list_move(entry, head) moves(entry, head)
#define list_splice_init(from, to) moves_all(from, to)
#define list_splice_tail_init(from, to) moves_all(from, to)
#undef set_bit
#define set_bit(bit, flags) ((void)(*(flags) |= 1ul << (bit)))
#undef spin_lock
#define spin_lock(place) \
  ((void)ELSEWHERE,      \
   (void)(w.is_over |= ((place) == &THE_OWNER->lock) & !THE_OWNER->connected))
#undef spin_unlock
#define spin_unlock(lock) ((void)ELSEWHERE)
#undef test_bit
#define test_bit(bit, flags) ((bool)(*(flags) >> (bit) & 1))
#undef wake_up_all
#define wake_up_all(queue) ((void)ELSEWHERE)
#undef WARN_ON
#define WARN_ON(condition) (!!(condition))
#undef xchg
#define xchg(place, value)           \
  ({                                 \
    __auto_type place_ = (place);    \
    __auto_type before_ = *(place_); \
                                     \
    *place_ = (value);               \
    before_;                         \
  })
#define __fuse_get_dev(file) DEVICE
#define __fuse_get_request(a) IF_CALLED(a, CHANGES)(__fuse_get_request, a)
#undef LIST_HEAD
#define LIST_HEAD(name) extern struct list_head name

#include "dev.c"

/* An object is at no address near 0. */
static __always_inline int is_there(const void *place) {
  return (unsigned long)place >= PAGE_SIZE;
}
/* Every two of these are apart, and nothing was done yet. */
static __always_inline int are_parts(void) {
  return is_there(THE_OWNER) & is_there(DEVICE) & is_there(&to_end) &
         ARE_APART(&w, DEVICE) & ARE_APART(&w, THE_OWNER) &
         ARE_APART(&w, &to_end) & ARE_APART(DEVICE, THE_OWNER) &
         ARE_APART(DEVICE, &to_end) & ARE_APART(THE_OWNER, &to_end) &
         ARE_APART(WATCHED, &to_end) &
         are_apart(TABLE, LISTS * sizeof(*TABLE), &to_end, sizeof(to_end));
}
static __always_inline int begins(void) {
  return are_parts() & !w.times & !w.is_over &
         (DEVICE->pq.processing == TABLE) & (OWNER_OF(DEVICE) == THE_OWNER);
}
/* The request is in the list that it has in the table, or in that to end. */
#define IS_IN_TABLE ((int)(w.in == &TABLE[NUMBER]))
#define IS_TO_END (w.in == &to_end)
#define IS_STILL                                                       \
  (are_parts() & !w.times & (w.is_ahead <= 1) & is_node(to_end.next) & \
   (DEVICE->pq.processing == TABLE))

/* At each turn: of fuse_dev_end_requests, */
bool ends_one_by_one(const struct list_head *head);
bool ends_one_by_one(const struct list_head *head) {
  return (head == &to_end) & are_parts() & is_node(to_end.next) &
         (w.times == !IS_TO_END);
}
/* of the two that go through a table, */
bool goes_through_a_table(const struct fuse_dev *fud,
                          const struct fuse_pqueue *fpq, unsigned int i);
bool goes_through_a_table(const struct fuse_dev *fud,
                          const struct fuse_pqueue *fpq, unsigned int i) {
  return IS_STILL & (fpq == &fud->pq) & may_be_next(fud, sizeof(*fud), true) &
         (IS_TO_END | (IS_IN_TABLE & ((w.is_ahead != 0) |
                                      ((fud == DEVICE) & (int)(i <= NUMBER)))));
}
/* where the one of the release is not one of those to come, */
bool goes_through_its_table(const struct fuse_dev *fud,
                            const struct fuse_pqueue *fpq, unsigned int i);
bool goes_through_its_table(const struct fuse_dev *fud,
                            const struct fuse_pqueue *fpq, unsigned int i) {
  return goes_through_a_table(fud, fpq, i) && !w.is_ahead;
}
/* of the abort, over the devices, over the requests that are copied from or to
 * right now, and over those in the queue, which are none of a table,
 */
bool walks_the_devices(const struct fuse_dev *fud);
bool walks_the_devices(const struct fuse_dev *fud) {
  return IS_STILL & may_be_next(fud, sizeof(*fud), true) &
         ((!w.is_ahead) | (fud != NULL)) &
         (IS_TO_END | (IS_IN_TABLE & ((w.is_ahead != 0) | (fud == DEVICE))));
}
bool walks_what_is_copied(const struct fuse_dev *fud,
                          const struct fuse_pqueue *fpq);
bool walks_what_is_copied(const struct fuse_dev *fud,
                          const struct fuse_pqueue *fpq) {
  return walks_the_devices(fud) && fpq == &fud->pq;
}
bool walks_requests(const struct fuse_req *req);
bool walks_requests(const struct fuse_req *req) {
  return may_be_next(req, sizeof(*req), false);
}
bool has_all_to_end(void);
bool has_all_to_end(void) { return IS_STILL & IS_TO_END; }

/* Each request of a list that is ended is ended, and once. The proofs of the
 * release and of the abort take this for granted of fuse_dev_end_requests,
 * which they ask only with what this is given: end_requests_ends_each shows it.
 */
bool has_it_in_the_list(const struct list_head *head);
bool has_it_in_the_list(const struct list_head *head) {
  return (head == &to_end) & are_parts() & !w.times & IS_TO_END &
         is_node(to_end.next);
}
#define OF_ENDING(name, holds)        \
  bool name(struct list_head *head);  \
  bool name(struct list_head *head) { \
    (fuse_dev_end_requests)(head);    \
    return holds;                     \
  }
bool end_requests_then(const struct list_head *head);
bool end_requests_then(const struct list_head *head) { return w.times == 1; }
OF_ENDING(end_requests_ends_each, end_requests_then(head))
/* A little wrong, to see that the prover finds it. */
OF_ENDING(end_requests_leaves_each, w.times == 0)
OF_ENDING(end_requests_ends_each_twice, w.times == 2)

/* As a thread comes to the release of a device: the request is in its table. */
static __always_inline int has_it_in_a_table(void) {
  return begins() & IS_IN_TABLE & (to_end.next == &to_end);
}
#define OF_RELEASE struct inode *inode, struct file *file
bool is_released(OF_RELEASE);
bool is_released(OF_RELEASE) { return has_it_in_a_table() & !w.is_ahead; }
/* The close of a device ends what the daemon had of it. */
bool release_ends_each(OF_RELEASE);
bool release_ends_each(OF_RELEASE) {
  (void)fuse_dev_release(inode, file);
  return w.times == 1;
}
bool release_leaves_each(OF_RELEASE);
bool release_leaves_each(OF_RELEASE) {
  (void)fuse_dev_release(inode, file);
  return w.times == 0;
}
bool release_ends_each_twice(OF_RELEASE);
bool release_ends_each_twice(OF_RELEASE) {
  (void)fuse_dev_release(inode, file);
  return w.times == 2;
}

/* As a thread comes to the abort of a connection: the request is in the table
 * of any of its devices.
 */
#define OF_ABORT struct OWNER *owner, bool is_by_hand
bool is_aborted(OF_ABORT);
bool is_aborted(OF_ABORT) {
  return has_it_in_a_table() & (owner == THE_OWNER) & (w.is_ahead == 1);
}
static __always_inline void aborts(OF_ABORT) {
#if __has_include("dev.h")
  (fuse_chan_abort)(owner, is_by_hand);
#else
  (fuse_chan_abort)(owner);
#endif
}
/* The abort ends what any daemon had of it, or another abort was before it. */
bool abort_ends_each_or_was_before(OF_ABORT);
bool abort_ends_each_or_was_before(OF_ABORT) {
  aborts(owner, is_by_hand);
  return (w.times == 1) | (w.is_over != 0);
}
bool abort_ends_each(OF_ABORT);
bool abort_ends_each(OF_ABORT) {
  aborts(owner, is_by_hand);
  return w.times == 1;
}
bool abort_leaves_each(OF_ABORT);
bool abort_leaves_each(OF_ABORT) {
  aborts(owner, is_by_hand);
  return (w.times == 0) | (w.is_over != 0);
}

/* All that the proofs come to, to compare one kernel's with another's. */
bool every_claim(OF_RELEASE, OF_ABORT, struct list_head *head,
                 const struct fuse_dev *fud, const struct fuse_req *req,
                 unsigned int i);
bool every_claim(OF_RELEASE, OF_ABORT, struct list_head *head,
                 const struct fuse_dev *fud, const struct fuse_req *req,
                 unsigned int i) {
  return has_it_in_the_list(head) && end_requests_ends_each(head) &&
         is_released(inode, file) && release_ends_each(inode, file) &&
         is_aborted(owner, is_by_hand) &&
         abort_ends_each_or_was_before(owner, is_by_hand) &&
         ends_one_by_one(head) && goes_through_a_table(fud, &fud->pq, i) &&
         goes_through_its_table(fud, &fud->pq, i) && walks_the_devices(fud) &&
         walks_what_is_copied(fud, &fud->pq) && has_all_to_end() &&
         walks_requests(req) && any_node_then(head) &&
         steps_then(true, 0, 0, fud);
}
