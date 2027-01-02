# How it is derived that a request's `end` runs at most once

The daemon sees this as: a request is answered to its program once. Rows of
[table.txt](table.txt) rest on it: the `end` rows, and what the kernel holds of
the daemon's and gives back, as RELEASE and the `counted` rows say it
([references.h](references.h)), since most references are dropped by an `end`.
This derivation earns its place as far as those rows need it, and no further.
The code is [end_once.cc](end_once.cc).

**This is a stand-in.** It is a runner of paths for one claim about one struct,
and the prover of bedrock is to be the one prover. Once that proves the claim,
this code goes, with its tests. Until then it gets no more abilities: what it
cannot show is owed, and is a line of [end_unproved.txt](end_unproved.txt).

Derived is that `end` runs at most once, and never when sending the request
failed. That it runs at least once is not: a request that nobody answers or
aborts never ends.

What is not followed is refused, and then no kernel's rows are made. There are
three layers:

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
     this path set with an atomic `test_and_set_bit`, and once, and is given
     those same arguments.
   - Arguments that were or may have been sent with an `end` are not sent again,
     given another `end`, or given to the function that is their `end`. Those
     that this path sent are not changed, freed or given to others either.
   - Arguments are freed only by who shows that nobody else has them: who has
     them alone and did not send them, or has them back, and the function that
     is their `end`. What may be an address in arguments that others have is not
     freed. That is what `value` of a `fuse_in_arg` or `fuse_arg` may be, a
     `void *` in the arguments, and a `void *` that is in no struct. Who would
     put such an address elsewhere, also through a pointer of which is not known
     where it points, make a number of it, copy the struct that has it, or give
     it to a function that is not known only to read it, is refused: nobody
     could tell there what it is. So is who makes of a pointer to a `void *`, a
     `fuse_in_arg` or a `fuse_arg` one to another type, by which it could be
     read or written unseen.
   - What arguments lead to is, once they are sent with an `end`, what others
     have too. So is what a list or a field of another struct leads to.
   - Arguments may be put in a list, as its entry or its head, only by who has
     them alone and did not send them; who takes them out, by the link that
     they were found by, has them alone.
   - Where a struct has two of a field, as in an array or in two structs of one
     type, a path knows only what either may be. Such a struct may not have two
     `fuse_args` of which one is given an `end` or sent.
   - Arguments on the stack of a function that returns, and those that are
     freed, with an `end` or without, are not in a request any more: the path
     freed it, or saw its `FR_FINISHED`, which was clear when it was sent. That
     holds too where a caller has the request.
   - A wait returns one of the constants that its body returns, so that one that
     was not interrupted is told from one that was. A flag of zeroed arguments
     is 0 until the path sets it, unless fs/fuse sets it in arguments that
     others have.
   - `fuse_io_priv.async` is the same each time it is asked
     ([end_steady.h](end_steady.h)): fs/fuse sets it only while nobody else has
     the struct. Who is given a part of the struct, as `kref_put` and
     `queue_work` are, may call a function of fs/fuse with that part: one that
     does no more with it than `container_of` the struct.
   - Of numbers ([end_numbers.h](end_numbers.h)) a path knows whether they are
     negative. What is sent is as long as the bytes that were taken off one
     iterator, so its length is no error.
   - Who sends arguments with an `end`, and may get an error back though they
     were sent, is refused.
   - Others may have the arguments in a field of a `counted` struct, as
     `fuse_file.args`, only while they have no `end`, and only in one struct;
     who drops the last reference has them alone.
   - A function is run as the paths call it that lead there. One whose address
     goes where it may be called from, one that only a module calls, and one
     that is called as a variable goes out of scope, is run with objects of
     which nothing is known.
3. **Functions outside fs/fuse** ([read_bodies.h](read_bodies.h)). One that is
   given a part of an object is read down to its leaves: it may read and write
   that part, or keep its address in a list that it is given. Where a leaf has
   no body, or gives the address to assembly, it needs a row of
   [kernel_functions.cc](kernel_functions.cc) or a line of
   [end_unproved.txt](end_unproved.txt).

## Taken for granted

Of code outside fs/fuse, by its interface. None of it is work left:

- The rows of `kernel_functions.cc`, and the lines of `end_unproved.txt` but the
  two named below: locks, atomics, lists and allocators do what they are for. An
  allocator returns memory that nobody else has, or null.
- Who is given the address of a part of a struct, as a lock or a count in it,
  changes only that part. A work is given to nobody but its own `func`.
- The iterator that `read_iter`, `write_iter` or `direct_IO` is given has no
  more bytes than the `ssize_t` that they return can say. Each caller in 6.18
  and 7.3 sees to it: `rw_verify_area` refuses more; `import_iovec`,
  `import_ubuf`, `__kernel_read`, `__kernel_write`, splice and io_uring stop at
  `MAX_RW_COUNT`, which is below 2 GiB; loop, zloop, target and nfs give what
  one request of theirs has. Without it, a kvec of 2 GiB or more would make
  `fuse_async_req_send` return a negative length on 32 bits, and
  `fuse_direct_io` free a request that is on its way.
- `iov_iter_extract_pages` returns an error or how many bytes it took off its
  iterator, `iov_iter_single_seg_count` no more than are left, and only who is
  given an iterator puts bytes back.
- Memory that was freed is not used, but for arguments of a request.
- What `TRACE_EVENT` writes only reads what it is given as `const`.
- A `struct file` whose `private_data` is read as a `fuse_dev` is one of
  `/dev/fuse`.
- Code that is not read, as `cuse.c` or `virtio_fs.c`, sets no `end`, calls
  none, changes no `fuse_req.flags`, and gives a function of fs/fuse that sends
  only arguments that nobody has sent.

The `counted` rows and this rest on each other: each is about what happens next
on the word of what the other says of all that went before.

## Work left

- `fuse_remove_pending_req`, a function of fs/fuse: that a request which it
  takes off its list is in nobody else's hands. Its line of
  `end_unproved.txt` says what its proof must show. Until 6.18.51 and
  7.2.3 it is false for a server that sends FUSE_NOTIFY_RESEND. fusewire sends
  none (//fusewire:no_resend_test).
- A free of what the path does not know: that it is no address in arguments. An
  address of which the path knows that it may be one is never freed, and the
  ways by which it would lose sight of one are refused (above), but that these
  are all ways is not shown. 52 frees in fs/fuse rest on it. Its line of
  `end_unproved.txt` is that of `kfree`.
- The one use after free of [end_excused.h](end_excused.h): in the releases that
  it names, INIT's arguments are freed while the request has them, if the
  mounter asked for a synchronous INIT and was killed. fusewire never asks for
  one there.
