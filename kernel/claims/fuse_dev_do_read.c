// SPDX-License-Identifier: GPL-2.0-only
/* That the daemon is given no request that its sender gave up: claims for the
 * prover of bedrock about fuse_dev_do_read and fuse_remove_pending_req. This is
 * compiled as a file of the kernel's fs/fuse and is in no program of fusewire.
 *
 * The claims watch any one request and its queue. What the lock of the queue
 * keeps of the two is proven where a thread gives the lock back, and is taken
 * for granted where it gets it. A comment with `Owed` says what is left to
 * prove beside that, and where it is to come from.
 */
#include "dev_uring_i.h"
#if __has_include("dev.h")
#include "args.h"
#include "dev.h"
#define OWNER fuse_chan
#define OWNER_OF(fud) ((fud)->chan)
#define IS_ABORTED(owner) ((owner)->abort_with_err)
#define owner_name fch
#else
#include "fuse_dev_i.h"
#include "fuse_i.h"
#define OWNER fuse_conn
#define OWNER_OF(fud) ((fud)->fc)
#define IS_ABORTED(owner) ((owner)->aborted)
#define owner_name fc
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

/* A mistake that the reader could make where it takes a request: none. Each
 * wrong proof trusts one of the two predicates instead.
 */
enum { NO_MISTAKE, KEEPS_PENDING, TAKES_WITHOUT_LOCK };
unsigned int mistake(void);
unsigned int mistake(void) { return NO_MISTAKE; }
bool keeps_pending(unsigned int returned);
bool keeps_pending(unsigned int returned) { return returned == KEEPS_PENDING; }
bool takes_without_lock(unsigned int returned);
bool takes_without_lock(unsigned int returned) {
  return returned == TAKES_WITHOUT_LOCK;
}

/* The request and the queue, the device that reads, and what is known. */
struct watched {
  struct fuse_req *req;
  struct fuse_iqueue *fiq;
  struct fuse_dev *fud;
  unsigned int is_in;    /* the request is in the list of the queue */
  unsigned int is_held;  /* this thread has the lock of the queue */
  unsigned int is_mine;  /* this thread took the request from the list */
  unsigned int was_sent; /* the request was in the list */
  unsigned int is_gone;  /* its sender took it back: it was given up */
} w;

#define OWNER_OF_QUEUE(fiq) container_of(fiq, struct OWNER, iq)
#define IS_PENDING ((unsigned int)(w.req->flags >> FR_PENDING) & 1)
/* The conditions have no branches, which would be ways to follow. */
#define APART(one, size, other, other_size)                          \
  (((unsigned long)(one) - (unsigned long)(other) >= (other_size)) & \
   ((unsigned long)(other) - (unsigned long)(one) >= (size)))
#define ARE_APART(one, other) \
  APART(one, sizeof(*(one)), other, sizeof(*(other)))

/* What is linked to the queue: itself, the request, or one elsewhere. */
static inline bool is_node(const struct list_head *node) {
  const struct fuse_req *req = container_of(node, struct fuse_req, list);

  return (node == &w.fiq->pending) | (req == w.req) |
         (ARE_APART(req, w.req) & ARE_APART(req, OWNER_OF_QUEUE(w.fiq)) &
          ARE_APART(req, &w) & ARE_APART(req, w.fud));
}

/* What the lock keeps: a request that was sent has FR_PENDING as long as it is
 * in the list, and for good once it is given up.
 */
bool is_kept(void);
bool is_kept(void) {
  return ((!w.is_in) | (w.was_sent != 0)) &
         ((!w.was_sent) | ((w.is_gone != 0) & (IS_PENDING == 1) & !w.is_in) |
          ((!w.is_gone) & (IS_PENDING == !!w.is_in))) &
         is_node(w.fiq->pending.next) &
         ((w.fiq->pending.next != &w.req->list) | (w.is_in != 0));
}

/* The same, for Linux 6.18 to 6.18.50, 6.19, 7.0, 7.1 and 7.2 to 7.2.2. There
 * it is false once a daemon sends a RESEND, which sets FR_PENDING before it has
 * the lock (mended by ed9c881f3b49). fusewire sends none, which
 * //fusewire:no_resend_test checks.
 */
bool is_kept_without_resend(void);
bool is_kept_without_resend(void) { return is_kept(); }

/* What is asked of a place in the source. */
void check(bool holds);
void check(bool holds) {}
bool is_true(bool holds);
bool is_true(bool holds) { return holds; }

/* Owed, by the list of who stores `processing`: a device that reads has a table
 * of its own for what it is sent. fuse_dev_install_with_pq stores none where it
 * is given none, so each of its callers has to show that one is there already.
 */
#define HASHES (w.fud->pq.processing)
#define TABLE_SIZE (FUSE_PQ_HASH_SIZE * sizeof(struct list_head))
#define HAS_TABLE                                                        \
  ((HASHES != NULL) & APART(HASHES, TABLE_SIZE, w.fiq, sizeof(*w.fiq)) & \
   APART(HASHES, TABLE_SIZE, &w, sizeof(w)))
#define IS_BOOL (*(const u8 *)&IS_ABORTED(OWNER_OF_QUEUE(w.fiq)) <= 1)

/* What others leave as it was, when they have the lock or this thread has not:
 * they leave alone the request that it took, until it hands it over
 * (GIVES_AWAY), and only the sender of a request gives it up. Of a request that
 * is neither this says nothing, as it may be sent again, or freed.
 *
 * Owed, by the list of who stores these members: each other function that does
 * keeps this. Owed, by claims about each: so do those that the reader calls and
 * that CALL(others) is here in place of, which are fuse_copy_one,
 * fuse_copy_args, fuse_copy_finish, fuse_request_end, fuse_put_request,
 * queue_interrupt, and fuse_read_forget, which gives the lock back.
 */
bool others_then(unsigned int is_in, unsigned int is_pending,
                 unsigned int is_mine, unsigned int was_sent,
                 unsigned int is_gone, struct fuse_req *my_req,
                 struct fuse_iqueue *my_fiq, struct fuse_dev *my_fud,
                 unsigned int is_sender);
bool others_then(unsigned int is_in, unsigned int is_pending,
                 unsigned int is_mine, unsigned int was_sent,
                 unsigned int is_gone, struct fuse_req *my_req,
                 struct fuse_iqueue *my_fiq, struct fuse_dev *my_fud,
                 unsigned int is_sender) {
  return (w.req == my_req) & (w.fiq == my_fiq) & (w.fud == my_fud) & HAS_TABLE &
         IS_BOOL & !w.is_held & (w.is_mine == is_mine) &
         ((!(is_sender | is_mine)) |
          ((w.is_gone == is_gone) & (w.was_sent == was_sent))) &
         ((!is_mine) | ((!w.is_in) & (IS_PENDING == is_pending))) &
         ARE_APART(OWNER_OF_QUEUE(w.fiq), w.req);
}
/* What of that the reader has to leave so itself. */
bool others_first(unsigned int is_in, unsigned int is_pending,
                  unsigned int is_mine, unsigned int was_sent,
                  unsigned int is_gone);
bool others_first(unsigned int is_in, unsigned int is_pending,
                  unsigned int is_mine, unsigned int was_sent,
                  unsigned int is_gone) {
  return HAS_TABLE & IS_BOOL & !w.is_held &
         ARE_APART(OWNER_OF_QUEUE(w.fiq), w.req);
}
#define CHANGES(name)                                                          \
  void name(unsigned int is_in, unsigned int is_pending, unsigned int is_mine, \
            unsigned int was_sent, unsigned int is_gone);                      \
  void name(unsigned int is_in, unsigned int is_pending, unsigned int is_mine, \
            unsigned int was_sent, unsigned int is_gone) {}
#define CALL(name) name(w.is_in, IS_PENDING, w.is_mine, w.was_sent, w.is_gone)
CHANGES(others)

/* The premise of a lock, and only where it is taken. */
void gets_lock(void);
void gets_lock(void) {}
static __always_inline void locks(const spinlock_t *lock) {
  check(!w.is_held);
  CALL(others);
  if (lock == &w.fiq->lock) {
    gets_lock();
    w.is_held = 1;
  }
}
static __always_inline void unlocks(const spinlock_t *lock) {
  if (lock == &w.fiq->lock) {
    check(w.is_held);
    w.is_gone |= w.is_mine & IS_PENDING;
    check(is_kept());
    w.is_held = 0;
  }
  CALL(others);
}

int any_int(void);
int any_int(void) { return 0; }
struct list_head *any_node(void);
struct list_head *any_node(void) { return NULL; }
bool any_node_then(const struct list_head *returned);
bool any_node_then(const struct list_head *returned) {
  return is_node(returned) & ((returned != &w.req->list) | (w.is_in != 0));
}
/* A premise of locks: a list that is read under its lock is as it was written.
 */
bool is_empty(const struct list_head *head);
bool is_empty(const struct list_head *head) { return false; }
bool is_empty_then(const struct list_head *head, bool returned);
bool is_empty_then(const struct list_head *head, bool returned) {
  return returned == (head->next == head);
}

/* The list of the queue has any other first one, once a list is changed. */
static __always_inline void removes(const struct list_head *entry) {
  unsigned int is_taken = (entry == &w.req->list) & (w.is_in != 0);

  check((w.is_held != 0) | !is_taken);
  w.is_in &= is_taken - 1;
  w.is_mine |= is_taken;
  w.fiq->pending.next = any_node();
}
static __always_inline void adds(const struct list_head *entry,
                                 const struct list_head *head) {
  unsigned int is_ours = head == &w.fiq->pending;
  unsigned int is_sent = is_ours & (entry == &w.req->list);

  check((w.is_held != 0) | !is_ours);
  w.is_in |= is_sent;
  w.was_sent |= is_sent;
  w.fiq->pending.next = any_node();
}
/* FR_PENDING changes under the lock, or in what this thread has taken. */
static __always_inline void clears(unsigned int bit, unsigned long *flags) {
  check((flags != &w.req->flags) | (bit != FR_PENDING) | (w.is_held != 0) |
        (w.is_mine != 0));
  *flags &= ~(1ul << bit);
}

/* A call goes to a stand-in, and the function of that name stays as it is: in
 * front of its parameters, the first word is `struct`.
 */
#define SECOND(first, second, ...) second
#define CHOOSE(...) SECOND(__VA_ARGS__)
#define JOIN(one, other) one##other
#define WHEN_struct ~, DEFINES,
#define WHEN_FR_PENDING ~, TAKES,
#define IF_CALLED(first, then) CHOOSE(JOIN(WHEN_, first), then, )
#define DEFINES(name, ...) name(__VA_ARGS__)
#define CHANGES_ONLY(name, ...) CALL(others)
/* From here on this thread relies on nothing of the request: it is ended, or is
 * in a list from which a RESEND takes it to the queue again.
 */
#define GIVES_AWAY(the_request) (w.is_mine &= (the_request) != w.req)
#define ENDS(name, the_request) (GIVES_AWAY(the_request), CALL(others))
#define GIVES_ANY(name, ...) (CALL(others), any_int())
#define COUNTS(name, ...) ((void)0)
/* What the daemon is given is of no request that was given up. The two copies
 * of an INTERRUPT are of a variable of its own.
 */
#define IS_VARIABLE(from) \
  (!__builtin_strcmp(#from, "&ih") || !__builtin_strcmp(#from, "&arg"))
#define IS_GIVEN_UP(from)                                                   \
  ((container_of((struct fuse_in_header *)(from), struct fuse_req, in.h) == \
    w.req) &                                                                \
   (w.is_gone != 0))
#define COPIES(name, cs, from, size)                                      \
  (IS_VARIABLE(from) ? (void)0 : check(!IS_GIVEN_UP(from)), CALL(others), \
   any_int())
/* It gives the lock back. */
#define FORGETS(name, owner, fiq, ...) \
  (unlocks(&(fiq)->lock), CALL(others), any_int())
#define fuse_copy_args(a, ...) \
  IF_CALLED(a, GIVES_ANY)(fuse_copy_args, a, __VA_ARGS__)
#define fuse_copy_finish(a) IF_CALLED(a, CHANGES_ONLY)(fuse_copy_finish, a)
#define fuse_copy_one(a, ...) \
  IF_CALLED(a, COPIES)(fuse_copy_one, a, __VA_ARGS__)
#define fuse_put_request(a) IF_CALLED(a, ENDS)(fuse_put_request, a)
#define fuse_read_forget(a, ...) \
  IF_CALLED(a, FORGETS)(fuse_read_forget, a, __VA_ARGS__)
#define fuse_request_end(a) IF_CALLED(a, ENDS)(fuse_request_end, a)
#define queue_interrupt(a) IF_CALLED(a, GIVES_ANY)(queue_interrupt, a)
#define __fuse_get_request(a) IF_CALLED(a, COUNTS)(__fuse_get_request, a)

/* The proof stops where a request is about to be taken, and goes on from what
 * is_first says: that leaves fewer ways at once.
 */
#define TAKES(bit, flags)                                       \
  do {                                                          \
  takes:                                                        \
    if (any_int()) goto takes;                                  \
    if (mistake() == TAKES_WITHOUT_LOCK) unlocks(&w.fiq->lock); \
    if (mistake() != KEEPS_PENDING) clears(bit, flags);         \
  } while (0)
#undef clear_bit
#define clear_bit(bit, flags) IF_CALLED(bit, clears)(bit, flags)
#undef kill_fasync
#define kill_fasync(...) ((void)0)
#define list_add adds
#define list_add_tail adds
#define list_del removes
#define list_del_init removes
#define list_empty is_empty
#define list_move_tail(entry, head)   \
  (removes(entry), adds(entry, head), \
   GIVES_AWAY(container_of(entry, struct fuse_req, list)))
#undef refcount_dec
#define refcount_dec(count) ((void)0)
#undef set_bit
#define set_bit(bit, flags) (*(flags) |= 1ul << (bit))
#undef smp_mb
#define smp_mb() ((void)0)
#undef smp_mb__after_atomic
#define smp_mb__after_atomic() ((void)0)
#undef spin_lock
#define spin_lock locks
#undef spin_unlock
#define spin_unlock unlocks
#undef test_bit
#define test_bit(bit, flags) ((bool)(*(flags) >> (bit) & 1))
#define trace_fuse_request_sent(req) ((void)(req))
#undef wait_event_interruptible_exclusive
#define wait_event_interruptible_exclusive(...) (CALL(others), any_int())
#undef wake_up
#define wake_up(...) ((void)0)
#undef wake_up_sync
#define wake_up_sync(...) ((void)0)

#include "dev.c"

bool hashes(u64 unique, unsigned int returned);
bool hashes(u64 unique, unsigned int returned) {
  return returned < FUSE_PQ_HASH_SIZE;
}
/* What is trusted of fuse_req_hash. */
bool hash_has_a_place(u64 unique);
bool hash_has_a_place(u64 unique) {
  return hashes(unique, fuse_req_hash(unique));
}

/* The variables of fuse_dev_do_read, and of the claim that calls it. */
#define VARIABLES                                                             \
  struct fuse_dev *fud, struct fuse_copy_state *cs, struct OWNER *owner_name, \
      struct fuse_iqueue *fiq, struct fuse_pqueue *fpq,                       \
      struct fuse_req *my_req, struct fuse_iqueue *my_fiq,                    \
      struct fuse_dev *my_fud, struct fuse_copy_state *my_cs
#define ARE_MINE                                                              \
  ((w.req == my_req) & (w.fiq == my_fiq) & (w.fud == my_fud) &                \
   (fud == my_fud) & (cs == my_cs) & (fiq == my_fiq) & (fpq == &my_fud->pq) & \
   (owner_name == OWNER_OF_QUEUE(my_fiq)) & (w.is_mine <= 1) &                \
   ((!w.is_mine) | !w.is_in))

/* At the begin of each turn. */
bool is_again(VARIABLES);
bool is_again(VARIABLES) { return ARE_MINE & !w.is_held; }

/* The lock is held, and `req` is the first of the queue. */
bool is_first(VARIABLES, struct fuse_req *req);
bool is_first(VARIABLES, struct fuse_req *req) {
  return ARE_MINE & (w.is_held == 1) & is_kept() & HAS_TABLE & IS_BOOL &
         (&req->list == my_fiq->pending.next) &
         (&req->list != &my_fiq->pending) & ((req != w.req) | !w.is_gone);
}

/* An object of this type is there, at an address that is right for it. Only a
 * predicate can say so.
 */
bool bedrock_has_object(const void *place, size_t size);
#define IS_ALIGNED_RIGHT(place) \
  ((unsigned long)(place) % _Alignof(typeof(*(place))) == 0)
#define HAS_OBJECT(place) \
  (bedrock_has_object(place, sizeof(*(place))) && IS_ALIGNED_RIGHT(place))

/* Each is there, and an object of its own. Owed by fuse_dev_read and
 * fuse_dev_splice_read, which call fuse_dev_do_read.
 */
bool are_apart(struct fuse_dev *my_fud, struct file *file,
               struct fuse_copy_state *my_cs, size_t size,
               struct fuse_req *my_req, struct fuse_iqueue *my_fiq);
bool are_apart(struct fuse_dev *my_fud, struct file *file,
               struct fuse_copy_state *my_cs, size_t size,
               struct fuse_req *my_req, struct fuse_iqueue *my_fiq) {
  const struct OWNER *owner = OWNER_OF_QUEUE(my_fiq);

  return IS_ALIGNED_RIGHT(&w) && HAS_OBJECT(my_fud) && HAS_OBJECT(my_cs) &&
         HAS_OBJECT(my_req) && HAS_OBJECT(owner) &&
         ARE_APART(owner, my_req) & ARE_APART(&w, my_req) &
             ARE_APART(&w, owner) & ARE_APART(my_cs, &w) &
             ARE_APART(my_cs, my_req) & ARE_APART(my_cs, my_fiq) &
             ARE_APART(my_fud, &w) & ARE_APART(my_fud, my_req) &
             ARE_APART(my_fud, my_fiq);
}

/* A claim: a read of the device keeps each `check` above. */
#define READS(name)                                                \
  bool name(struct fuse_dev *my_fud, struct file *file,            \
            struct fuse_copy_state *my_cs, size_t size,            \
            struct fuse_req *my_req, struct fuse_iqueue *my_fiq);  \
  bool name(struct fuse_dev *my_fud, struct file *file,            \
            struct fuse_copy_state *my_cs, size_t size,            \
            struct fuse_req *my_req, struct fuse_iqueue *my_fiq) { \
    unsigned int is_sender = 0;                                    \
                                                                   \
    if (&OWNER_OF(my_fud)->iq != my_fiq) return true;              \
    w.req = my_req;                                                \
    w.fiq = my_fiq;                                                \
    w.fud = my_fud;                                                \
    w.is_held = w.is_mine = 0;                                     \
    fuse_dev_do_read(my_fud, file, my_cs, size);                   \
    return true;                                                   \
  }
READS(reads_none_given_up)
READS(reads_none_given_up_without_resend)

/* A claim of the sender: `holds` is true of a request that was sent, after the
 * sender asked for it back and was told whether that `is_back`.
 */
#define ASKS_BACK(name, holds)                                   \
  bool name(struct fuse_req *my_req, struct fuse_iqueue *my_fiq, \
            struct fuse_dev *my_fud);                            \
  bool name(struct fuse_req *my_req, struct fuse_iqueue *my_fiq, \
            struct fuse_dev *my_fud) {                           \
    unsigned int is_sender = 1;                                  \
    bool is_back;                                                \
                                                                 \
    w.req = my_req;                                              \
    w.fiq = my_fiq;                                              \
    w.fud = my_fud;                                              \
    w.is_held = w.is_mine = w.is_gone = 0;                       \
    w.was_sent = 1;                                              \
    is_back = fuse_remove_pending_req(my_req, &my_fiq->lock);    \
    return holds;                                                \
  }
/* What it has back was given up, and only that: no reader takes it then. */
ASKS_BACK(has_back_what_it_gave_up, is_back == (w.is_gone != 0))
ASKS_BACK(has_back_what_it_gave_up_without_resend, is_back == (w.is_gone != 0))
/* A little wrong, as above. */
ASKS_BACK(has_back_what_it_has_sent, is_back)

/* The same of a sender. Owed by request_wait_answer and
 * fuse_uring_remove_pending_req, which call fuse_remove_pending_req.
 */
bool two_are_apart(struct fuse_req *my_req, struct fuse_iqueue *my_fiq,
                   struct fuse_dev *my_fud);
bool two_are_apart(struct fuse_req *my_req, struct fuse_iqueue *my_fiq,
                   struct fuse_dev *my_fud) {
  const struct OWNER *owner = OWNER_OF_QUEUE(my_fiq);

  return IS_ALIGNED_RIGHT(&w) && HAS_OBJECT(my_fud) && HAS_OBJECT(my_req) &&
         HAS_OBJECT(owner) &&
         ARE_APART(owner, my_req) & ARE_APART(&w, my_req) &
             ARE_APART(&w, owner) & ARE_APART(my_fud, &w) &
             ARE_APART(my_fud, my_req);
}

/* What is taken for granted of a request and its queue holds before the request
 * is sent, and when it is the first of the list. A table is there, as above.
 */
#define GRANTED(name, the_request_is_in)                                   \
  bool name(struct fuse_req *my_req, struct fuse_iqueue *my_fiq,           \
            struct fuse_dev *my_fud);                                      \
  bool name(struct fuse_req *my_req, struct fuse_iqueue *my_fiq,           \
            struct fuse_dev *my_fud) {                                     \
    w.req = my_req;                                                        \
    w.fiq = my_fiq;                                                        \
    w.fud = my_fud;                                                        \
    w.is_held = w.is_mine = w.is_gone = 0;                                 \
    w.is_in = w.was_sent = the_request_is_in;                              \
    my_req->flags = the_request_is_in ? 1ul << FR_PENDING : 0;             \
    my_fiq->pending.next =                                                 \
        the_request_is_in ? &my_req->list : &my_fiq->pending;              \
    IS_ABORTED(OWNER_OF_QUEUE(my_fiq)) = false;                            \
    if (!HAS_TABLE) return true;                                           \
    return is_kept() && others_then(w.is_in, IS_PENDING, 0, w.was_sent, 0, \
                                    my_req, my_fiq, my_fud, 0);            \
  }
GRANTED(granted_of_a_new_request, 0)
GRANTED(granted_of_a_sent_request, 1)

/* So does what others do hold of a RESEND, for its sender and for a reader that
 * handed it over: the request is in the list again.
 */
bool granted_of_a_resend(struct fuse_req *my_req, struct fuse_iqueue *my_fiq,
                         struct fuse_dev *my_fud, bool is_sender);
bool granted_of_a_resend(struct fuse_req *my_req, struct fuse_iqueue *my_fiq,
                         struct fuse_dev *my_fud, bool is_sender) {
  return granted_of_a_sent_request(my_req, my_fiq, my_fud) &&
         (!HAS_TABLE ||
          others_then(0, 0, 0, 1, 0, my_req, my_fiq, my_fud, is_sender));
}

/* All that the proofs come to, to compare one kernel's with another's. */
bool every_claim(struct fuse_dev *my_fud, struct file *file,
                 struct fuse_copy_state *my_cs, size_t size,
                 struct fuse_req *my_req, struct fuse_iqueue *my_fiq);
bool every_claim(struct fuse_dev *my_fud, struct file *file,
                 struct fuse_copy_state *my_cs, size_t size,
                 struct fuse_req *my_req, struct fuse_iqueue *my_fiq) {
  return are_apart(my_fud, file, my_cs, size, my_req, my_fiq) &&
         two_are_apart(my_req, my_fiq, my_fud) &&
         reads_none_given_up(my_fud, file, my_cs, size, my_req, my_fiq) &&
         has_back_what_it_gave_up(my_req, my_fiq, my_fud) &&
         reads_none_given_up_without_resend(my_fud, file, my_cs, size, my_req,
                                            my_fiq) &&
         has_back_what_it_gave_up_without_resend(my_req, my_fiq, my_fud) &&
         is_kept_without_resend() && hash_has_a_place(size) &&
         granted_of_a_new_request(my_req, my_fiq, my_fud) &&
         granted_of_a_resend(my_req, my_fiq, my_fud, true) && is_true(true) &&
         any_node_then(&my_req->list) && is_empty_then(&my_req->list, true) &&
         others_then(0, 0, 0, 0, 0, my_req, my_fiq, my_fud, 0) &&
         is_again(my_fud, my_cs, OWNER_OF(my_fud), my_fiq, &my_fud->pq, my_req,
                  my_fiq, my_fud, my_cs) &&
         is_first(my_fud, my_cs, OWNER_OF(my_fud), my_fiq, &my_fud->pq, my_req,
                  my_fiq, my_fud, my_cs, my_req);
}
