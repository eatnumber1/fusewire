# The claims that prove rows

A `reply#N` row says what a function of fs/fuse returns by a condition.
`//kernel/rows:rows_RELEASE` also writes each as a claim about the source, for
bedrock's prover: a function of C that is true for whatever it is called with.
They are in the directory `NAME.claims` (the output group `claims`): for each
source of fs/fuse a file of its name, which includes it, and `list.txt`.

```text
claim SOURCE FUNC_N_SIDE | given `X`, `Y` | loops F, G
wrong SOURCE FUNC_N_SIDE_answer
wrong SOURCE FUNC_N_SIDE_turned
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
