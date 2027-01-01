# How it is derived that a request's `end` runs at most once

What the `end` rows of [table.txt](table.txt) rest on, and why
[references.h](references.h) need not take for granted that the `end` of a
request's arguments runs at most once, and never when sending them failed. That
it runs at least once is not derived: a request that nobody answers or aborts
never ends. The code is [end_once.cc](end_once.cc).

What is not followed is refused, and no function, struct or kernel is excused by
its name. There are three layers:

1. **Statements** ([end_gate.h](end_gate.h), on
   [syntax_gate.h](syntax_gate.h)). Every struct that has a `fuse_args` or a
   `fuse_req` in it, or leads to one, is tracked. A use of one that a path would
   not show is refused: a copy of its bytes, a cast to another type, assembly, a
   union in which something overlaps `end`, the address of `end` or of
   `fuse_req.args`, and `fuse_req.flags` but by a function of one bit.
   `FR_FINISHED` is compared by its number, and nothing may clear it.
2. **Paths** ([end_runner.h](end_runner.h), [end_state.h](end_state.h)). Each
   function that may run is followed along each of its paths, and into each
   function that it calls, with what it is given there. A state has the objects
   that the path knows: whether they are new, whether others have them, whether
   `end` is set, and whether they were sent, or may have been. No two states are
   joined.
   - `end` may be called only of the arguments of a request whose `FR_FINISHED`
     this path set with an atomic `test_and_set_bit`, and once.
   - Arguments that were or may have been sent with an `end` are not sent again,
     given another `end`, or given to the function that is their `end`. Those
     that this path sent are not changed or freed either.
   - Who sends arguments with an `end`, and may get an error back though they
     were sent, is refused.
   - Others may have the arguments in a field of a `counted` struct, as
     `fuse_file.args`, only while they have no `end`, and only in one struct;
     who drops the last reference has them alone.
   - A function is run as the paths call it that lead there. One whose address
     goes where it may be called from, and one that only a module calls, is run
     with objects of which nothing is known.
3. **Functions outside fs/fuse** ([read_bodies.h](read_bodies.h)). One that is
   given a part of an object is read down to its leaves: it may read and write
   that part, or keep its address in a list that it is given. Where a leaf has
   no body, or gives the address to assembly, it needs a row of
   [kernel_functions.cc](kernel_functions.cc), which someone wrote after reading
   its source.

## Taken for granted

- The rows of `kernel_functions.cc`, and that each is true of every kernel.
- `test_and_set_bit` and `refcount_dec_and_test` are atomic, and return what
  their names say. An allocator returns memory that nobody else has, or null.
- Memory that was freed is not used. So nothing is said of a path that frees
  arguments of which it cannot tell whether they were sent. There is one:
  `fuse_direct_io` frees them if `!io->async || nres < 0`. That this is when
  they were not sent, or were answered, is not derived, since it rests on
  `io->async` staying as it is and on the size being no negative number.
- Code that is not read, as `cuse.c` or `virtio_fs.c`, sets no `end`, calls
  none, and changes no `fuse_req.flags`.
- A module gives a function of fs/fuse that sends only arguments that nobody has
  sent.
- What `TRACE_EVENT` writes only reads what it is given as `const`.
- A `struct file` whose `private_data` is read as a `fuse_dev` is one of
  `/dev/fuse`.
