# The claims that prove rows

A `reply#N` row says what a function of fs/fuse returns by a condition.
`//kernel/rows:rows_RELEASE` also writes each as a claim about the source, for
bedrock's prover: a function of C that is true for whatever it is called with.
They are in the directory `NAME.claims` (the output group `claims`): for each
source of fs/fuse a file of its name, which includes it, and `list.txt`.

```text
claim SOURCE FUNC_N_SIDE | given `X`, `Y` | loops F, G | trusts F, G P | requires P
wrong SOURCE FUNC_N_SIDE_answer | trusts F, G P | requires P
wrong SOURCE FUNC_N_SIDE_turned | trusts F, G P | requires P
no claim FILE:FUNC#N SIDE | WHY
```

- SIDE is `then` or `else` of an `if`, and `holds` for a row that says when
  something holds. A side that goes on returns nothing that is known, and has no
  line.
- `bool FUNC_N_SIDE(PARAMETERS)` calls FUNC once. Each condition is of the
  values at the entry of FUNC: what a local variable is made of is written in
  its place. `got` is what FUNC returns, as a number: `got == -5 || got == 0` is
  that it is one of these, and not that it may be each.
- `given` has what a BUG_ON before the condition stops the machine for. Who
  calls FUNC has to see to it, and the claim does not say that they do.
- `loops` has the functions with a loop that FUNC leads to.
- A `wrong` has that the answer is not so, or that it is where the condition
  does not hold. The prover has to refute both. If it does not, the claim says
  nothing: its condition never holds, or FUNC returns that whatever it is.
- A side has no claim where the other returns nothing else: it would say
  nothing.
- A condition that is read by READ_ONCE has no claim: it is read again in FUNC,
  and another may change it in between.
- Only the number that is returned is claimed. What else the row says, as that
  an inode is bad or may be, has a `no claim` line in the words of the row.

## What a call brings

The entry of a function does not say what the daemon wrote, or which inode there
is. A claim has a variable of its own for it (`stand_ins.h`). A line says what a
proof takes for granted for that, where there is something. Some of it is owed:
until that is proven too, the claim is not whole.

- `trusts F P` is that P, a function of the file, holds of each call of F: of
  its arguments and then `got`, what it returns. Where P reads a field after the
  call, the parameters of the claim follow, by their names (`my_fc`). `trusts F`
  alone is that F is called. P is a definition and no fact about F: it gives a
  name to what this one call brought, by constants that nothing else says
  anything of. So P is not owed. It is owed of F that it keeps no address that
  it is given, and that it changes nothing that the row reads but what its
  arguments are for, or what P names. Who writes the proof has to know each F,
  and to have both proven of it: that list is not here.
- `requires P` is that P holds of the parameters: that they are apart from the
  variables of the claims, and that an inode that is found is at no address that
  an error or null has. That is owed of who calls FUNC, and of F.

The variables are `extern const`, so that no call changes them, whatever it
does. `claims_inode` is not: the kernel writes to an inode that it has found.

| the call | what stands for it |
|---|---|
| `fuse_copy_one(cs, &v, sizeof(v))` | `v` is `FUNC_said`, and it returns `claims_copied`. Where that is 0, the bytes are those of `FUNC_said`. |
| `fuse_ilookup(...)` | it returns `&claims_inode`, or null where `claims_is_found` is 0 |
| `fuse_copy_finish`, `down_read`, `up_read` | nothing |
| `fc->x`, read after one of the first two | `FUNC_reads_x`: what the field is when the last of them returns, as P says. A side has no claim where a macro reads it. What a function reads that the condition calls is as at the entry. |

Calls behind the condition are named too, as a proof goes there. A second copy
or lookup may bring something else than the first, as may one in a loop, or one
that another function makes. Where a way has such a one behind the condition, a
line names none of those behind it; and where the condition rests on the first,
the side has no claim.
