# How the copies of a request are derived

What the rows `whole` and `read` of the table rest on ([table.txt](table.txt)).

## The copy helpers: copy_whole.cc

Whether fs/fuse's copies of a number of bytes copy all of them, in order, or
fail:

- fuse_copy_one, between a copy state and the kernel's memory;
- fuse_copy_page or fuse_copy_folio, between a state and a part of a page, which
  may give the pipe that part instead;
- fuse_copy_pages or fuse_copy_folios, which has the last do so for each page of
  a request.

Each path through them is run (path_runner.h) both ways, to the daemon and from
it, with what is left to copy as a value of its own: a copy takes from that, and
the pointer, the offset and the number are followed until they say the same
again. The room that is left in the state's page is followed too, and what else
the state says must follow from what was copied: where the next byte goes, and
which buffer of the pipe is next. A state whose page is taken from it has no
room until it is given another. A path that stores in the bytes, or clears a
page, is refused, but where they are yet to be copied over. So is one that calls
a function outside fs/fuse that is not in one of the three lists of
copy_whole.cc and gives it more than numbers, and one with assembly or a
cleanup. One that fails returns a number below 0, and none changes which request
the state has. The loop over the pages is run with up to three of them.

Taken for granted:

- memcpy does as it says, and kmap_local_folio and kmap_local_page give the
  address of the page's bytes;
- the functions outside fs/fuse in the lists of copy_whole.cc do as those say:
  those in kLeaveBytes leave the bytes of a page as they are, those in
  kOfRequest change only the place in the request that they are given, and those
  in kClear clear only the page that they are given;
- a request has each page that it counts, and nobody else changes it, or which
  way the state copies, during the copy;
- no page is moved in the place of the reply's (`move_pages`, `move_folios`):
  that is read (user_memory_read.txt), as is which page the state has, how much
  of it is for the bytes, and where (fuse_copy_fill). It was read too that these
  leave which request the state has, and fail below 0.

## A read of /dev/fuse: read_request.cc

How much of a request a read of /dev/fuse gives: the header, then each argument,
the last by pages where the request says so. The function that gives a request
to a reader is run (path_runner.h) for each number of arguments that a request
can have, with and without pages, and so is fuse_copy_args by itself, which
copies a reply's too. A path that says it gave a request must have copied all of
that one, in that order, and return the length that its header has; any other
must fail, or copy nothing of a request. An interrupt and a FORGET are messages
of their own: a header that a function makes, with an opcode that is always the
same, and then whole structs that it makes or that a FORGET has. That what these
have is right was not derived.

Taken for granted:

- fuse_copy_one, fuse_copy_pages and fuse_copy_folios copy what they are given,
  or fail with a number below 0, and leave which request the state has, as the
  `whole` rows have it (copy_whole.h);
- nobody else changes a request while it is copied, and what is not of fs/fuse
  and is given a place in one that is not the header, or assembly, changes that
  place alone.
