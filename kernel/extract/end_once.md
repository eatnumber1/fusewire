# How it is derived that a request's `end` runs at most once

What the `end` rows of [table.txt](table.txt) rest on, and why
[references.h](references.h) need not take for granted that the `end` of a
request's arguments runs at most once, and never when sending them failed. That
it runs at least once is not derived: a request that nobody answers or aborts
never ends. The code is [end_once.cc](end_once.cc).

What is not followed is refused. Two lists say what is let pass without being
derived, and nothing else is: [end_unproved.txt](end_unproved.txt), and the one
use after free of [end_excused.h](end_excused.h). There are three layers:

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
   - Arguments on the stack of a function that returns, and those that are
     freed, with an `end` or without, are not in a request any more: the path
     freed it, or saw its `FR_FINISHED`, which was clear when it was sent. That
     holds too where a caller has the request.
   - A wait returns one of the constants that its body returns, so that one that
     was not interrupted is told from one that was. A flag of zeroed arguments
     is 0 until the path sets it, unless fs/fuse sets it in arguments that others
     have.
   - `fuse_io_priv.async` is the same each time it is asked
     ([end_steady.h](end_steady.h)): fs/fuse sets it only while nobody else has
     the struct.
   - Of numbers ([end_numbers.h](end_numbers.h)) a path knows whether they are
     negative, and that the bytes of the pages that were taken are no more than
     were asked for, so that what was sent is no error.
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
   its source, or a line of [end_unproved.txt](end_unproved.txt), whose proof is
   still to come.

## Taken for granted

- The rows of `kernel_functions.cc`, and that each is true of every kernel.
- `test_and_set_bit` and `refcount_dec_and_test` are atomic, and return what
  their names say. An allocator returns memory that nobody else has, or null.
- Memory that was freed is not used, but for arguments of a request.
- Code outside fs/fuse that is given the address of a part of a `fuse_io_priv`,
  as its lock or its count, changes only that part.
- Code that is not read, as `cuse.c` or `virtio_fs.c`, sets no `end`, calls
  none, and changes no `fuse_req.flags`.
- A module gives a function of fs/fuse that sends only arguments that nobody has
  sent.
- What `TRACE_EVENT` writes only reads what it is given as `const`.
- A `struct file` whose `private_data` is read as a `fuse_dev` is one of
  `/dev/fuse`.
