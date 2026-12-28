# How it is derived which requests are answered and interrupted

What `reply=` and `interrupt=` in the derived rows of the table rest on, and its
rows `awaits` and `interrupts` ([table.txt](table.txt)). The code is
answers.cc.

Three bits of a request's flags decide them: FR_ISREPLY (it has an answer),
FR_SENT (the daemon was given it, and an answer is awaited) and FR_INTERRUPTED
(the process that waits for it was). Each place in fs/fuse that names the flags
must be a function of one bit that is known there, or what bitops.h asks of
their address; anything else makes each row `may`.

1. A send. The functions that make a request of a `struct fuse_args`, in a
   variable of their own, are run (path_runner.h), with `noreply` not set and
   set, until others have the request: `send_req` is called with it, or it is
   put in a list. What FR_ISREPLY is then is `reply=`. The memory of a request
   is 0 at first.
2. An answer that is awaited. Each function that sets FR_SENT, or puts a
   request in `processing`, the list in which an answer finds its request, is
   run for a request that has an answer and for one that has none, and an
   `awaits` row says for which of them it may.
3. An INTERRUPT. The function that puts a request in the list of those to
   interrupt is run for one without FR_SENT, and may not come to that, unless
   what calls it asks for the bit, sets it, or has the request from
   `processing`: those that call it, by `send_interrupt`, are then run in the
   same way, and where one of them may come to it, those that call that one. And
   each that calls it is run for one
   without FR_INTERRUPTED, and may not come to it. So only
   what is awaited, and has that bit, is interrupted. The functions that set the
   bit are followed up, by who calls them with the request, to who has it in a
   variable of its own. Those are sends, and have `interrupt=may` where some
   `awaits` row has their `reply=`.

A send's row has what the functions come to that its `via` leads to.

Taken for granted:

- the functions of a bit do as their names say, and no other function outside
  fs/fuse changes a request's flags, whose struct is fs/fuse's own;
- nobody else has a request before `send_req`, or the list, does;
- a function that makes a request changes FR_ISREPLY no more once others have it
  (one that made none, and changes it, is not derived);
- a request that the kernel asks memory for without fail (__GFP_NOFAIL) has it;
- a function that is given a request by a list, or by `send_req`, is one of
  those that set FR_SENT, when the daemon is given it;
- what puts a request in `processing` names that list where it does. The ring
  puts it there before it sets FR_SENT, so that a request is there does not say
  that it was sent. But who finds one there does so for an answer, and what is
  answered was given to the daemon;
- FR_SENT is taken from a request only to send it again (FUSE_NOTIFY_RESEND).
  Where who calls asks for the bit, and not who holds the queue's lock, that may
  be between the two: the daemon may then read the INTERRUPT of a request it was
  given once, before it reads that one again.
