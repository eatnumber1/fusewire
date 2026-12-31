# How it is derived that a request's `end` runs at most once

What the `end` rows of the table rest on ([table.txt](table.txt)), and why
[references.h](references.h) no longer has to take for granted that a request's
`end` callback runs at most once and never when sending the request failed. The
code is [end_once.cc](end_once.cc).

This derives **at most once** (and never on a failed send), not **at least
once**: a request that the daemon never answers and the connection never aborts
never reaches `fuse_request_end`. What `references.h` relies on is that `end`
never runs twice on the same arguments, and never runs after a send function
returned an error (where the caller cleans up or frees the arguments itself).

The analysis is **refuse by default** in four layers, built on the shared
transitive type closure and syntax gate ([syntax_gate.h](syntax_gate.h)) and
CFG worklist ([cfg_worklist.h](cfg_worklist.h)), with no named function
exceptions and no `PathRunner`:

1. **Layer 0: Transitive type closure and syntactic allow-list.**
   Starting from `struct fuse_args` and `struct fuse_req`, every record holding
   one by value or by pointer at any depth (`T_args`, `T_args_holder`,
   `T_args_owner`, `T_req`, `T_req_owner`, `T_deep_owner`) and every callback
   table holding pointers to functions reaching a send, setter, or `end` caller
   (`T_cb_table`) is tracked. Every file-scope variable and every function body
   in `fs/fuse/` is checked by a `StmtClass` switch whose `default:` refuses
   any unnamed C form on a tracked object:
   - Unions may never hold `T_req`, `T_args_owner`, or `T_req_owner`; a union
     holding `T_args`/`T_args_holder` is allowed only if every non-args member
     is strictly smaller than the minimum byte offset of `fuse_args.end` over
     all embedded `fuse_args` instances (tracked by canonical `RecordDecl *`
     so unnamed unions are checked too).
   - Whole-record copies, pass/return by value, `memcpy`/`memmove` (outside
     `TRACE_EVENT` copying from `const struct fuse_req *`), partial or non-zero
     `memset`, inline assembly, `volatile` access (except `WRITE_ONCE` of a
     `static const` callback table into `fiq->ops`), and function-local
     `static` tracked variables are refused.
   - Pointer casts are restricted to canonical `container_of` / `list_*entry` /
     `rb_entry` (verified field offset), `void * -> T *` from zeroing/flag
     allocators / `ERR_PTR` / `NULL` / verified opaque slots (`file->private_data`,
     `req->ring_entry`, `ctx->read_ctx`, `wpc->wb_ctx`, and verified callback
     `void *` parameters), `T * -> void *` to allow-listed primitives or
     verified opaque slots or `(void *)(p + k)` trailing payload (`k >= 1`),
     and `io_uring_cmd_to_pdu`. Every store into each opaque slot across
     `fs/fuse/` is checked to have the exact same record type as its reads
     (allowing non-tracked non-`T *` stores into `file->private_data` only in
     `static` functions confined to `file_operations` tables disjoint from all
     tables that read `file->private_data` as `struct fuse_file *`).
   - Address-of (`&`) is refused for `&args->end`, `&req->args`, `&local_ptr`,
     `&owner->tracked_ptr_field`, and cast/shifted `&obj->non_tracked_field`.
   - GNU binary conditional (`?:`), compound literals, comma operators (except
     non-tracked compile-time checks like `io_uring_cmd_to_pdu` and
     `list_for_each_entry_safe` steps on `T_req *`/`T_req_owner *`), arbitrary
     ternaries (except null-preserving `p ? &p->sub : NULL`), and arbitrary
     statement expressions (except canonical `container_of`,
     `list_first_entry_or_null`, and allocator macros such as `alloc_hooks` /
     `kzalloc_obj`) are refused.
   - `fuse_args.end` may only be assigned a compile-time function constant
     (never `NULL`), null-tested, or called directly as `req->args->end(...)`;
     `T_args_owner` records may not be embedded by value or initialized with a
     non-null `fuse_args` pointer; `fuse_req.flags` may only be touched by
     known constant-bit operations ([bit_ops.h](bit_ops.h)) and `FR_FINISHED`
     (matched by numeric bit value) is never cleared; sensitive function
     addresses may only appear in `args->end = fn`, `static const` /
     `extern const` file-scope tables, or verified external caller arguments.
   - External calls on tracked objects must be on the explicit allow-list
     (allocators, frees, error/list/rbtree/waitqueue/refcount/bitop helpers,
     `memset`, `trace_*`, `_printk` on `T_req_owner`, or verified callers).
     Allocators count as zeroing only when inherently zeroing (`kzalloc*`,
     `kmem_cache_zalloc*`, `kvzalloc*`) or passed a pure bitwise-OR containing
     `___GFP_ZERO_BIT`.
2. **Layer 1: At most once per `struct fuse_req`.** Every function calling
   `fuse_args.end` (only `fs/fuse/dev.c:fuse_request_end`) runs a fixed-point
   CFG dataflow with a 3-bit lattice (`gated`, `ended`, `freed`) per
   `struct fuse_req *`. Every `req->args->end(...)` must be strictly dominated
   by an atomic `test_and_set_bit(FR_FINISHED, &req->flags) == 0` on the same
   `req`, before `req` is freed (`kmem_cache_free` or helper summary), and at
   most once on every path, with no recursion or helper `end` calls.
3. **Layer 2: At most once per send, and never on a failed send.** Bottom-up
   summaries identify fresh zero-allocated `struct fuse_req *` producers,
   `req->args = args` attachers (`fuse_args_to_req`), and `req` publishers
   (`NO_ESCAPE`, `ALWAYS_PUBLISH_ONCE`, `PUBLISH_IFF_TRUE`). Each primary
   owner of `req->args = ...` and each `.c` wrapper forwarding
   `struct fuse_args *` (such as `req.c` from 7.2 on) runs a finite-lattice CFG
   dataflow verifying that `args` is attached only to a fresh unattached `req`,
   never escapes otherwise, and is published at most once (`sent_count <= 1`):
   - `fuse_simple_background` / `fuse_chan_send_bg` and
     `fuse_simple_notify_reply` / `fuse_chan_send_notify_reply` never publish
     or end `req` on any non-zero return (`never when it fails`), on both
     `/dev/fuse` and io_uring (`fuse_uring_queue_bq_req`).
   - `__fuse_simple_request` / `fuse_chan_send` waits for the reply and returns
     `req->out.h.error`, so if `args->end` were set it could run `end` and
     return an error (`may run when it returns an error`).
4. **Layer 3: Bottom-up summaries, owner invariants, aliasing, and post-send
   reuse.** A monotonic fixed-point CFG dataflow computes per-parameter
   summaries (`needs_clean`, `arms`, `sends_sync`, `sends_async`,
   `may_send_async`, `frees`, `owner_effect`, `owner_dirty_fields`) and
   `returns_fresh_clean_unique`, enforcing:
   - **Aliased arguments**: calling a `fs/fuse` function with two tracked
     arguments that resolve to the same object, an owner-child pair, or
     compatible unknown objects is refused unless both parameters are strictly
     read-only.
   - **Double loads**: repeated loads from the same owner field (`ff->args`),
     list (`list_first_entry_or_null` without `list_del`), or opaque slot
     (`file->private_data`, `ctx->read_ctx`, `req->ring_entry`) share one
     canonical object ID and start `ARMED_OR_UNKNOWN` unless covered by a
     verified owner invariant.
   - **Post-send reuse**: once an object is sent asynchronously (`kSentAsync`),
     re-sending, arming, modifying, `memset`-ing, or freeing it is refused
     (except along an error path where the safe async funnel returned non-zero,
     such as `err == -ENOMEM`). After a helper with both sync and async paths
     (`kMaybeSentAsync`, as in `fuse_direct_io`), re-sending or arming is
     refused while error-path/sync cleanup (`kfree`) is allowed.
   - **`CLEAN_UNTIL_LAST_REF` owner invariant**: a pointer field `S.f` on a
     `counted` struct ([references.h](references.h), non-circular because
     `counted` depends only on Layers 0-2) stays `CLEAN` while all stores are
     `NULL` or linearly consumed `FRESH_CLEAN_UNIQUE`, no read leaks `S.f`, and
     every arming of `s->f` is dominated by `refcount_dec_and_test(&s->count)`
     on the exact same owner access path and post-dominated by `kfree(s)`
     (proving `fuse_file_put` with no named exception).
   - **`CLEAN_LINEAR` owner invariant & external caller contract**:
     `static const` callback tables with non-read-only owner effects (such as
     `fuse_iomap_read_ops`) may never be aliased or leaked, and every external
     caller (`fs/iomap/buffered-io.c` etc.) is verified on its CFG not to copy
     `ctx` and not to call a `CONSUMES_ONCE` slot (`submit_read` in
     6.19..7.1.13) more than once or after consumption.

## Taken for granted

- Atomic bit operations (`test_and_set_bit` and its architecture/lock variants)
  and `refcount_dec_and_test` are atomic across CPUs and return the previous
  bit value or whether the count reached zero.
- No code outside the analysed `fs/fuse` and caller sources modifies
  `fuse_req.flags`, overwrites `struct fuse_req`, sets `fuse_args.end`, or
  calls `fuse_args.end` (an excluded module such as `cuse.c` or `virtio_fs.c`,
  if loaded, is not analysed).
- VFS dispatches `file_operations` tables disjointly: a `struct file` whose
  `f_op` is a non-`fuse_file` table (such as `/dev/fuse`'s `fuse_dev_operations`
  or `fusectl`) is never passed to a callback of a `file_operations` table that
  reads `file->private_data` as `struct fuse_file *`.
- No use-after-free of `struct fuse_req` or `struct fuse_file`: memory freed by
  `kmem_cache_free` or `kfree` is not accessed again through an earlier
  pointer, so a racing `fuse_request_end` cannot observe a reallocated request
  with `FR_FINISHED` cleared and another `fuse_file_put` cannot observe
  `ff->args` after `refcount_dec_and_test(&ff->count)` and `kfree(ff)`.
- `kmem_cache_zalloc`, `kzalloc`, `kvzalloc` (and `alloc_hooks` / `kzalloc_obj`
  macros wrapping them) return fresh zeroed memory (or `NULL`, and never `NULL`
  with `__GFP_NOFAIL`), `kmem_cache_free`/`kfree` free it, and the allow-listed
  non-escaping helpers (`INIT_LIST_HEAD`, `list_empty`, `list_is_head`,
  `list_del*`, `rb_erase`, `RB_CLEAR_NODE`, `RB_EMPTY_NODE`,
  `init_waitqueue_head`, `refcount_*`, `IS_ERR`/`PTR_ERR`/`ERR_PTR`,
  `PTR_ERR_OR_ZERO`, `trace_*`, and `_printk` on `T_req_owner`) neither publish
  the object to another thread nor modify or call `end`.
- In `fuse_direct_io`, where `fuse_send_read` / `fuse_send_write` may send
  either synchronously or asynchronously depending on `io->async`, the caller's
  `if (!io->async || nres < 0) fuse_io_free(ia)` guard matches the path taken
  (since `fuse_async_req_send` only leaves `end` armed when `io->async` is true
  and `nres >= 0`).
- Passing an already-published `struct fuse_req *` to `request_wait_answer` /
  `queue_interrupt` / `send_interrupt` operates on the same `struct fuse_req`
  protected by its single atomic `FR_FINISHED` gate.
