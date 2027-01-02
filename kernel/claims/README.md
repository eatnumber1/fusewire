# Claims about the kernel's own code

Each file of C here is compiled as a part of a source of the kernel, in each
release, and has claims: functions that return true whatever they are given.
Those about what a system call writes to its caller's memory share
`caller_memory.h`, and are of the first and the last release alone. The prover
of bedrock
([its README](https://github.com/eatnumber1/bedrock/blob/main/bedrock/equivalence/README.md))
proves that they do. `BUILD.bazel` has a table of each kind of proof:

| Table | What a row is |
| --- | --- |
| `CLAIMS` | A claim, the function that it is about, and the lines of its specification |
| `MORE` | Lines that the specification of a claim has in one release alone |
| `WRONG` | A wrong claim, or a right one with a wrong line, and the check that the solver has a case against |
| `PROVEN` | The releases that the proofs of a function are of. `same_program_test` shows that each other release has the program of one of these |

## What is trusted must be granted

A `trusted F F_then` line says what a proof takes for granted of a call: that
`F_then` holds after it. A `requires` line of the claim itself says what it
takes for granted of its arguments. **The prover does not check either one.** If
such a line is false in a state that a kernel can have, the proof leaves that
state out, and passes.

So each of these lines has a claim of its own, `granted_of_*`: for each state
that a kernel has, what the line says is true there. To write one:

1. List the states, the odd ones first: a file that is in no list, one whose
   inode is gone, one that has no `args` as the daemon has no open.
2. Build each state from separate allocations (`are_allocations`), and by what
   the kernel itself does to come to it. Nothing else may be assumed.
3. Return what the trusted line says.

Write it before you trust the line. Two lines here were wrong until they had
such a claim: that what is linked to a file lies outside the file, which is
false for one that is in no list, as it is linked to itself; and that the parts
of a release are apart, which is false where there are neither `args` nor an
inode.

`F_then` must say what the call leaves as it was, not how things were when the
claim began. "The byte is as it was at the start" gives back a byte that the
code itself has overwritten by then, and the proof passes over that store. So
give `F` the value from before the call, and let `F_then` compare with that. Or
have the prover show before each call what `F_then` says after it, with a line
`requires F F_first`.

What a `granted_of_*` claim cannot show, such as that only the last reference to
a file finds its `args` ready, is about what other functions keep. Name it in a
comment at the line. It is a claim to prove of those functions.

## A wrong claim beside the right ones

A proof can also pass because it asks for nothing. So claims that have the same
lines in `CLAIMS` have at least one wrong twin in `WRONG`, and the solver must
have a case against it, by the check that the row names. Only `granted_of_*`
claims have none, as they ask just what a trusted line says. A twin of which the
prover says only `may be undefined` does not count: that says nothing of the
claim.
