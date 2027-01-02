# fusewire

A C++ library for FUSE servers on Linux, over io_uring. It speaks the kernel's
protocol itself, without libfuse: it takes each request, decodes it, hands it to
a file system of coroutines and encodes the answer. The coroutines are
[ringwork](https://github.com/eatnumber1/ringwork)'s. It was split off from
[dircachefs](https://github.com/eatnumber1/dircachefs), which still uses a
commit from before the older server, one thread that read every request from
`/dev/fuse`, was removed (its last is `fab61b7`).

New here? [The tutorial](docs/tutorial.md) writes a first file system and mounts
it.

## Libraries

Each is a target of `//fusewire`, with a header of the same name, which has the
details. [DESIGN.md](DESIGN.md) says how the parts work together, why they are
as they are, and what is missing.

| Target | What it is for |
| --- | --- |
| `connection` | Serves a mount from its INIT to its end, with the parts below |
| `file_system` | A file system as a class of coroutines, one for each request, whose results are the replies |
| `kernel_holds` | The nodes and open files that the kernel holds, each kept until the kernel lets go of it |
| `notices` | What a file system may tell the kernel of its own accord, such as to ask for attributes again |
| `caller` | Who sent a request: its caller's credentials, from the request and `/proc` |
| `proc_dir` | What `/proc` says of the thread that sent a request |
| `init_choice` | What a file system answers to `FUSE_INIT` |
| `backing_file` | A file that the kernel reads and writes itself, without the server (passthrough) |
| `init_answer` | The answer to the kernel's INIT, which grants FUSE over io_uring |
| `fuse_mount` | The data of the `mount(2)` of a FUSE file system |
| `kernel_ring` | Whether the kernel has FUSE over io_uring and it is turned on |
| `ring_server` | The threads that serve a connection, 8 for each CPU, each with a ring |
| `own_requests` | Requests that the server has the kernel send it, so that one that waits gets a slot |
| `own_file` | A regular file of the server's own mount that no program sees, which one of the ways to do that needs |
| `ring_threads` | Which threads a server has, 8 for each CPU or one for all, and which queues of the kernel each serves |
| `cpu_share` | What the ring threads of one CPU share, and each decision about it |
| `shared_list` | The lists of slots that they share |
| `ring_slot` | The memory of one request at a time, and the commands that hand it to the kernel and back |
| `payload_pool` | The memory that all slots of a queue share for zero copy, and the commands that make such a queue |
| `put_whole` | Gives a program a value from memory by the rule of `getxattr` and `listxattr` |
| `transfer` | The data of a read or a write on its way between the program and a file, which a file system directs and never sees |
| `ring_command` | How a command of FUSE over io_uring is written |
| `device_messages` | The forgets and interrupts, which come through `/dev/fuse` even when a ring gets the requests |
| `connection_end` | Ends a connection that a ring serves, on a signal |
| `fuse_wire` | The wire format: requests decoded, replies encoded. No system calls |
| `linux_uapi_fuse` | The pinned `<linux/fuse.h>` ([linux_uapi](third_party/linux_uapi/README.md)) |

The newer code is in the C++ namespace `fusewire`, and the older still in
`dcfs`. `fuse_mount` still names the file system type `fuse.dcfs`. The library's
[design](https://claude.ai/artifact/Jfu4Lyj9ZN5QraE7kTzL4S) says why it serves
over io_uring alone.

`//fusewire/testonly` has helpers for tests, such as `raw_fuse`, a FUSE server of
a small tree that keeps every message it reads.

## What the kernel does

`//kernel` has what the kernel's own FUSE client sends and accepts, read from
its source, for each stable release of Linux since 6.18.

| Package | What it has |
| --- | --- |
| `//kernel/extract` | The static analysis of `fs/fuse`, on Clang, and what it finds: [table.txt](kernel/extract/table.txt) has each request's shape and each rule of an answer, and [architectures.txt](kernel/extract/architectures.txt) what differs on others than x86-64. What it cannot derive fails the build |
| `//kernel/rows` | The analysis run on each kernel. `table_check_test` fails when the table is not what they give, byte for byte |
| `//kernel/claims` | Proofs, for any input, that the kernel's own code does what rows of the table say: now those of `fuse_copy_out_args`, in each release, and that the release of a file, which `fuse_file_put` sends, asks for no argument of an answer. And what calls such as `statx`, `readlinkat`, `getxattr`, `getdents64` and three commands of `ioctl` write to their caller's memory. [Its page](/kernel/claims/README.md) says how to add one. The claims are C that is compiled as a part of the kernel, so those files alone are GPL-2.0-only, and they are in no program. `senders_test` checks what the proofs take for granted of each request |
| `//kernel/stores` | Which functions of ext4, and of what makes its inodes and opens its files, store the table of a file's operations. [DESIGN.md](/DESIGN.md) has what is not proven of that |
| `//kernel/layouts` | A test that each struct of the FUSE protocol has one layout on every architecture |
| `//kernel/observed` | The requests that the running kernels were seen to send, and a test that the table explains each |
| `//kernel/facts` | Tests of what the kernels themselves do with a FUSE server, in guests with Linux 6.12, 6.18 and 7.3 (bedrock and [fsgauntlet](https://github.com/eatnumber1/fsgauntlet)) |

`//fusewire:decoder_check_test` sets the decoder and the encoders against the
table. After a change of the analysis, `bazel run //kernel/rows:table_regen`
writes the table again.

## Proofs

`//proofs` has the proofs, by crux-llvm, that the decoder accepts and refuses a
request exactly as the table says, for every message of any length, and that
the encoders write what each kernel takes. For each there are planted mistakes
that the tool must find. `//proofs:shapes_test` fails when a request that
fusewire decodes has neither a proof nor a reason in
[unproved.txt](proofs/unproved.txt). What a proof takes for granted of a kernel
is made from the table where a row says it ([facts.bzl](proofs/facts.bzl)), and
`NAME_rests_on.txt` beside it says what is still owed. `//fusewire/proof` has
tests that are proofs as well.

## Models

[formal/](formal/README.md) has models in TLA+ of the ring server's concurrency:
the order of lookups, replies and forgets, the slots that a thread adds, the
interrupts, and the end of a connection. A change of a step that a model has
changes the model too.

The analysed kernels, Clang's libraries and the rule that checks a model come
from dircachefs, the guests and their kernels from bedrock, and the rule that
tests a file system in a guest from fsgauntlet. Only fusewire's own build
depends on dircachefs and fsgauntlet. A project that uses fusewire gets neither.

A comment that names a file of `docs/`, `dcfs/` or `test/qemu/` means
dircachefs's.

## The examples

[`//examples/hello`](examples/hello/hello.cc) is a file system with one file in
it, which [the tutorial](docs/tutorial.md) explains step by step.

[`//examples/loopback`](examples/loopback/loopback.h) is a file system on
`file_system` that serves an existing directory and passes every operation on to
it: `loopback.cc` has the requests. Both programs mount, serve and end with
[`serve_mount.cc`](examples/serve_mount.cc).

```sh
echo 1 >/sys/module/fuse/parameters/enable_uring
bazel run //examples/loopback -- /srv/source /mnt
```

The kernel reads and writes its files without asking the server, where it can.
This has [a limitation](DESIGN.md#passthrough) for a file that is made setuid in
the source itself while a user has it open for writing through the mount.

The package `guest` in each has its tests, in guests with Linux 6.18 and 7.3.
`//examples/loopback/suites` runs the suites of
[fsgauntlet](https://github.com/eatnumber1/fsgauntlet) on the loopback:
pjdfstest, LTP's lock tests, SibylFS, Connectathon's lock test and pynfs.
xfstests takes too long for each change, so run that by hand:

```sh
bazel test //examples/loopback/suites:xfstests_test
```

## Benchmarks

`//bench:loopback_bench` runs the same operations on one directory, on the
example's mount of it, and on a mount by libfuse's `passthrough_hp`
([third_party/libfuse](third_party/libfuse/README.md)), by one thread and by one
for each CPU. Both servers use FUSE over io_uring, and let the kernel keep no
attributes. Each has two mounts: on `fusewire` and `libfuse` the server gets
every read and write, and on `fusewire_passthrough` and `libfuse_passthrough`
the kernel makes them itself. `--config=release` leaves out the assertions of
all programs, and optimises each as a whole (ThinLTO). As root, with
`enable_uring` on as above:

```sh
bazel run --config=release //bench:loopback_bench -- /a/directory \
    --benchmark_repetitions=5 --benchmark_enable_random_interleaving \
    --benchmark_report_aggregates_only
```

The directory should be on the file system that you care about: a server waits
where the source does. With more than 12 threads, reads and writes on libfuse's
mount also wait for each other: the kernel lets 12 be under way at once
(`max_background`), which the example leaves as it is and fusewire's raises. For
each write on libfuse's mount the kernel also asks for an extended attribute.
fusewire's example takes setuid away from a file itself
(`FUSE_HANDLE_KILLPRIV_V2`), so that it need not.

[`//bench:parallel_bench`](/bench/parallel_bench.h) is a library that measures
how a server gains from more CPUs, and how long its readers wait while another
program writes. What answers the requests is given to it, so it compares ways to
do that. `//bench:parallel_bench_empty` measures with nothing behind the server.

`//bench/guest` tests that the benchmarks run. It says nothing of how fast.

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

`bazel test //...` runs every test. Those that need root or a certain kernel,
`//fusewire/guest` and `//kernel/facts`, run in guests that the build makes, so
the machine needs neither. `--config=sanitize` adds the address and
undefined-behaviour sanitizers, `--config=msan` the memory sanitizer and
`--config=tsan` the thread sanitizer, which reports races that are none outside
`//fusewire/...` ([DESIGN.md](DESIGN.md)). They leave out the proofs, the tests
that link Clang and the benchmark, which runs libfuse. Presubmit also runs
`bazel test --config=sanitize_extract //kernel/extract:all` for the extractor
tests that link Clang.

Without BuildBuddy the first run compiles Clang, which takes long. To leave out
what needs it, add
`--build_tag_filters=-clang_libraries --test_tag_filters=-clang_libraries`.

[`instruction_counts_test`](fusewire/instruction_counts_test.cc) holds how many
instructions fusewire takes for a request of each kind, without the kernel's,
how often it has memory from the heap for it, and how much of that a waiting
request holds, to [numbers in a file](fusewire/instruction_counts.txt) ([how it
works](https://github.com/eatnumber1/bedrock#instructions-of-each-operation)).
When one changes by more than 1%, or how often memory is had at all, its failure
has the command that corrects the file. For a number that rises, the commit
needs a line `Grows: fusewire/instruction_counts.txt REASON`. A request takes no
system call of fusewire's own there: the ring makes one for all that it has.
[The same test of the example](examples/loopback/instruction_counts_test.cc)
holds which system calls the loopback makes for a request.

[`shared_memory_test`](fusewire/shared_memory_test.cc) holds what two requests
share in fusewire, when two CPUs answer them at once, to
[a list](fusewire/shared_memory.txt) that only shrinks ([how it
works](https://github.com/eatnumber1/bedrock#memory-that-two-requests-share)).
Two requests for different files share nothing. Two for one file share the lock
of its part of the node table, the count of who uses the node, and what a LOOKUP
writes of it. The file system there shares nothing itself.

`bazel coverage //fusewire/... //kernel/...` measures what the tests and the
guests run of `fusewire/` and `kernel/`. CI fails if that falls below the
`coverage_floor.txt` of either, if no test measures a file there, or if a change
lowers the floor. When tests raise it, raise the floor to what the check prints.

CI also fails for each line or branch of the two that a commit adds or
changes and no test runs ([the rule](https://github.com/eatnumber1/bedrock/blob/main/docs/rules/style/never-lower-coverage.md)).
Both pass over the files that a floor names as unmeasured.
For one that no test can run, add a row to
the directory's `coverage_exempt_lines.md`.

## BuildBuddy

`--config=remote` builds and tests on [BuildBuddy](https://app.buildbuddy.io).
Its key stays out of this repository: put these lines in your `~/.bazelrc`, the
last one to make it the default.

```text
common:remote --remote_header=x-buildbuddy-api-key=KEY
common:remote --bes_header=x-buildbuddy-api-key=KEY
common --config=remote
```

Without them everything is built on your machine. `--config=local` does that for
one command where the default is remote. CI builds on
BuildBuddy too.

Who can push here needs no key: the workflow `.github/workflows/run.yml` runs
one Bazel command on a pushed branch. Bazel is then on a runner of GitHub's, and
the builds and tests are on BuildBuddy.

```bash
gh workflow run run.yml --ref BRANCH -f command='test //...'
gh run list --workflow=run.yml --branch=BRANCH
```

With `-f commands='["test //a", "test //b"]'` instead, each command has a job of
its own, and four of them run at once.

## The rules

`AGENTS.md` has the rules of this project. It is generated: a shared rule is
changed in
[bedrock](https://github.com/eatnumber1/bedrock/blob/main/groundrules/README.md),
and what is fusewire's own in `docs/rules/_agents.md`. To take newer rules, move
the pin of bedrock in `MODULE.bazel`. After either change:

```sh
bazel mod deps --lockfile_mode=update
bazel run //:shared_update -- "$PWD"
```

It also brings the files that are the same in every project that uses bedrock:
`bedrock.bazelrc`, `buildbuddy.bazelrc`, `buildbuddy.yaml`, `.mergify.yml`,
`.github/workflows/`, `.clang-format`, `.bazelversion` and `REPO.bazel`. Do not
edit them: what differs here is in `.bazelrc` and in `shared_files()` of
`BUILD.bazel`. `//docs/rules:agents_current_test` and `//:shared_test` fail
until that is done.

[Programs](https://github.com/eatnumber1/bedrock/blob/main/groundrules/README.md#the-checks-of-the-files)
check some of the rules. Each build runs them on its C and C++, and CI runs them
on every file. To do that here:

```sh
bazel run @bedrock//checks:tree_checks
```

`source_checks.txt` lists what was there before a check came. It only shrinks.

CI also reads the commits of a pull request, with the
[Weakens check](https://github.com/eatnumber1/bedrock/blob/main/groundrules/README.md#the-weakens-check)
(`weakens.conf` says what are tests here) and the
[checks of messages and lists](https://github.com/eatnumber1/bedrock/blob/main/groundrules/README.md#the-other-checks-of-a-range).

## Submitting a change

Changes reach `main` through [Mergify](https://docs.mergify.com/merge-queue/)'s
merge queue (`.mergify.yml`). When a pull request is reviewed and its checks
`//:presubmit` and `//:redundant_tests` pass, ask Mergify's API to queue it
(below). The queue tests it on top of `main` and of the pull requests ahead of
it, and submits its commits by a rebase: each keeps its message, but its id
changes. So it holds only its own commits, each fit for `main`.

[BuildBuddy](https://www.buildbuddy.io/docs/workflows-config) makes the check
`//:presubmit` (`buildbuddy.yaml`) on a saved machine, whose Bazel has read the
tree already; `main`'s run once a day keeps the machine fresh. A step that fails
lets the next ones run, and the last step lists those that failed. A pull
request from a fork gets no key and fails at once.

```bash
curl -sS -w '%{http_code}\n' -X POST \
    https://api.mergify.com/v1/repos/eatnumber1/fusewire/merge-queue/pull/NUMBER/queue
```

202 says that the request is recorded. A pull request that is reviewed before
its checks have passed waits for that. In a cloud thread the environment adds
the key, and no thread sees it; russ's machine has none yet, and russ can
comment `@mergifyio queue` instead. The same call brings a pull request back
that left the queue for a failure that is not its own.

- A push [cancels the request, or takes the pull request out of the
  queue](https://docs.mergify.com/commands/queue/). Ask again once the new
  commits are reviewed. Dequeue a pull request before you close it (`POST` to
  `.../pull/NUMBER/dequeue`): GitHub reports no push to it while it is closed.
- A change of the base alone does not start `//:redundant_tests`. If a pull
  request is based on another one, change its base to `main` first and push
  then. If it is pushed already, close it and reopen it.
- CI fails if that rebase would give other files than the branch has, as when a
  merge commit resolved a conflict. Rebase the branch on `main` then.
- The queue takes no pull request from a fork, because its tests could read the
  repository's BuildBuddy key. Push its commits to a branch here, once you have
  read them.

## Licence

[PolyForm Noncommercial 1.0.0](LICENSE). A commercial use needs a licence of its
own; the file says whom to ask.
