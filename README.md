# fusewire

A C++ library for FUSE servers on Linux. It speaks the kernel's protocol on
`/dev/fuse` itself, without libfuse: it reads each request, decodes it, hands it
to a file system and encodes the answer. It was split off from
[dircachefs](https://github.com/eatnumber1/dircachefs), which uses it.

## Libraries

Each is a target of `//fusewire`, with a header of the same name, which has the
details.

| Target | What it is for |
| --- | --- |
| `fuse_wire` | The wire format: requests decoded, replies encoded. No system calls |
| `fuse_request` | One request: its caller's credentials and its one reply |
| `session_loop` | The loop that reads requests and hands them to a file system |
| `init_choice` | What a file system answers to `FUSE_INIT`, and the bounds of that |
| `fuse_mount` | The data of the `mount(2)` of a FUSE file system |
| `kernel_cache` | Tells the kernel to drop what it has cached |
| `interrupts` | Requests that the kernel has interrupted |
| `proc_dir` | What `/proc` says of the thread that sent a request |
| `linux_uapi_fuse` | The pinned `<linux/fuse.h>` ([linux_uapi](third_party/linux_uapi/README.md)) |

`//fusewire/testonly` has helpers for tests: `raw_fuse`, a FUSE server of a small
tree that keeps every message it reads, and `observed`, the shapes of the
requests that kernels send.

The code is still in the C++ namespace `dcfs`, and `fuse_mount` still names the
file system type `fuse.dcfs`. A comment that names a file of `docs/`, `dcfs/` or
`test/qemu/` means dircachefs's.

fusewire is being rewritten as a library of coroutines for FUSE over io_uring
alone ([design](https://claude.ai/artifact/Jfu4Lyj9ZN5QraE7kTzL4S)), on
[ringwork](https://github.com/eatnumber1/ringwork). The new code is in the
namespace `fusewire`, and nothing outside can use it yet:

| Target | What it is for |
| --- | --- |
| `ring_slot` | The memory of one request at a time, and the commands that hand it to the kernel and back |
| `init_answer` | The answer to the kernel's INIT, which grants FUSE over io_uring |
| `kernel_ring` | Whether the kernel has FUSE over io_uring and it is turned on |
| `connection_end` | Ends a connection that a ring serves, on a signal |
| `ring_server` | The threads that serve a connection, one for each CPU, each with a ring |
| `ring_threads` | Which threads a server has, one for each CPU, and which queues of the kernel each serves |

## Using it

fusewire is in no registry, so `MODULE.bazel` names a commit of it, and of
[bedrock](https://github.com/eatnumber1/bedrock) and ringwork, which it depends
on:

```starlark
bazel_dep(name = "fusewire")
git_override(
    module_name = "fusewire",
    commit = "...",
    remote = "https://github.com/eatnumber1/fusewire.git",
)
```

Copy the `git_override`s of those two and the lines about the toolchain from the
[MODULE.bazel](MODULE.bazel) here. A label is then `@fusewire//fusewire:fuse_wire`
and an include `"fusewire/fuse_wire.h"`.

## Tests

`bazel test //...` runs the tests that need neither root nor a kernel. The tests
of `fuse_request` and `session_loop` need both. They are in dircachefs, which has
the harness that boots a kernel for them, and so are the proofs of the decoder.
`--config=sanitize` adds the address and undefined-behaviour sanitizers.

## BuildBuddy

`--config=remote` builds and tests on [BuildBuddy](https://app.buildbuddy.io).
Its key stays out of this repository: put these lines in your `~/.bazelrc`, the
last one to make it the default.

```
common:remote --remote_header=x-buildbuddy-api-key=KEY
common:remote --bes_header=x-buildbuddy-api-key=KEY
common --config=remote
```

Without them everything is built on your machine. `--config=local` does that for
one command where the default is remote. CI builds on BuildBuddy when the
repository has the secret `BUILDBUDDY_API_KEY`, and on its runner when not.

## Submitting a change

Changes reach `main` through [Mergify](https://docs.mergify.com/merge-queue/)'s
merge queue (`.mergify.yml`). When a pull request is reviewed and its check
`test` passes, put the label `submit` on it. The queue tests it on top of
`main` and of the pull requests ahead of it, and submits its commits by a rebase:
each keeps its message, but its id changes. So it holds only its own commits,
each fit for `main`.

- A push takes the label off (`.github/workflows/submit-label.yml`). Set it again
  once the new commits are reviewed and that run has ended. If the run failed, run
  it again first: until it passes, the queue doesn't take the pull request.
- CI fails if that rebase would give other files than the branch has, as when a
  merge commit resolved a conflict. Rebase the branch on `main` then.
- The queue takes no pull request from a fork, because its tests could read the
  repository's BuildBuddy key. Push its commits to a branch here, once you have
  read them.

## Licence

[PolyForm Noncommercial 1.0.0](LICENSE). A commercial use needs a licence of its
own; the file says whom to ask.
