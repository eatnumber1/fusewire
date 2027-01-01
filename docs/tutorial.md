# Write a file system with fusewire

This tutorial writes a file system with one file in it, `greeting`, and mounts
it. The code takes about 250 lines. You need C++ and Bazel, but no knowledge of
FUSE.

The finished code is in [`//examples/hello`](/examples/hello/hello.cc), and a
test runs it on Linux 6.18 and 7.3. Every piece of C++ below is a part
of it.

## Try it first

You need Linux 6.18 or newer, and root. fusewire talks to the kernel through
io_uring, which the kernel does only if its administrator has turned that on:

```sh
sudo modprobe fuse
echo 1 | sudo tee /sys/module/fuse/parameters/enable_uring
```

The setting is the whole machine's, and lasts until the next boot. Build the
program, and mount the file system:

```sh
bazel build //examples/hello
mkdir /tmp/hello
sudo bazel-bin/examples/hello/hello /tmp/hello
```

The program stays in the foreground. In another terminal:

```text
$ ls /tmp/hello
greeting
$ cat /tmp/hello/greeting
Hello, world!
$ sudo umount /tmp/hello
```

The unmount ends the program. Ctrl-C does too, and unmounts first.

## How it works

When a program uses a file in the mount, the kernel sends your program a
request, such as "what is `greeting` in this directory?" or "read 4096 bytes of
this file". fusewire receives it and calls a method of your class. What the
method returns is the answer.

Your class derives from nothing. fusewire finds its methods by their names when
it is compiled, and [`file_system.h`](/fusewire/file_system.h) has the name,
the arguments and the result of each. Only `Lookup` and `Getattr` must be there,
and the two types `Node` and `OpenFile`, which come next. For any other that you
leave out, the kernel gets a sensible answer: a file system without `Write`
cannot be written to. This tutorial's class has six:

| Method | The kernel asks |
| --- | --- |
| `Lookup` | What does this name in this directory lead to? |
| `Getattr` | What are the size, mode and owner of this file? |
| `Open`, `Read` | Open this file, and give me this part of it |
| `Opendir`, `Readdir` | Open this directory, and give me the names in it |

## Nodes

A **node** is what your file system knows about one file or directory. Its type
is up to you. Here nothing changes, so a file's attributes are all there is to
know:

```cpp
struct HelloNode final {
  explicit HelloNode(const struct stat &st) : attr(st) {}
  const struct stat attr;
};
```

The class says which type it is, and does the same for its
[open files](#reading-the-file):

```cpp
class Hello final {
 public:
  using Node = HelloNode;
  using OpenFile = HelloFile;
```

fusewire's results contain them. Above the class stand short names for the two
that it returns, and for what each request begins with:

```cpp
using Entry = fusewire::Entry<HelloNode>;
using Opened = fusewire::Opened<HelloFile>;
using ::fusewire::Header;
```

Each node also has a number, which the kernel calls it by. You choose the
numbers, except for the directory that the mount shows, the root. That one is
always `FUSE_ROOT_ID`:

```cpp
constexpr uint64_t kRootId = FUSE_ROOT_ID;
constexpr uint64_t kGreetingId = kRootId + 1;
```

Two files must never have the same number at the same time.

## Finding a file

To open `/tmp/hello/greeting`, the kernel first asks for the name `greeting` in
the root:

```cpp
co::Co<absl::StatusOr<Entry>> Hello::Lookup(
    const Header & /*header*/, HelloNode & /*parent*/,
    const dcfs::LookupRequest &request) {
  if (request.name != kName) {
    co_return bedrock::ErrnoToStatus(ENOENT, request.name);
  }
  co_return Entry{.id = kGreetingId,
                  .node = fusewire::Borrowed(greeting_),
                  .attr = greeting_.attr,
                  .entry_timeout = kKept,
                  .attr_timeout = kKept};
}
```

Several things here hold for every method:

- It is a **coroutine**: it returns a `co::Co`, and answers with `co_return`.
  That lets a method wait for something without holding up a thread
  ([below](#when-a-method-has-to-wait)).
- An **error** is a status made from an errno. The program that asked gets that
  errno, here "No such file or directory".
- The **header** says who asks: the user, the group and the process. Only a
  `Release` comes from nobody.

The kernel remembers the answer for as long as the timeouts say, and does not
ask again until then. Here that is an hour. If your files can change without the
kernel's knowledge, use a short time or `absl::ZeroDuration()`.

`Borrowed` says that `Hello` itself keeps the node, because the file is always
there. For a file that comes and goes, make the node with `fusewire::MakeNode`:
it then stays until the kernel has forgotten it. Either way, fusewire hands the
same object back with each request about that file. So `Getattr` only has to
look inside:

```cpp
co::Co<absl::StatusOr<AttrReply>> Hello::Getattr(
    const Header & /*header*/, HelloNode &node,
    HelloFile *absl_nullable /*file*/,
    const dcfs::GetattrRequest & /*request*/) {
  co_return AttrReply{.attr = node.attr, .timeout = kKept};
}
```

The attributes matter: the kernel reads no further than `st_size`, and the type
bits in `st_mode` tell it what is a directory.

## Reading the file

An **open file** is what you keep from an open to its close. Each open gets one
of its own, so it is the place for a file descriptor or a buffer. Here it holds
the text:

```cpp
struct HelloFile final {
  explicit HelloFile(std::string_view data) : text(data) {}
  const std::string text;
};
```

`Open` makes one:

```cpp
co::Co<absl::StatusOr<Opened>> Hello::Open(
    const Header & /*header*/, HelloNode & /*node*/,
    const dcfs::OpenRequest & /*request*/) {
  co_return Opened{.file = std::make_unique<HelloFile>(kText)};
}
```

fusewire keeps it, and hands it to each `Read`:

```cpp
co::Co<absl::StatusOr<size_t>> Hello::Read(const Header & /*header*/,
                                           HelloFile &file,
                                           const dcfs::ReadRequest &request,
                                           std::span<char> out) {
  std::string_view text = file.text;
  text.remove_prefix(std::min<size_t>(request.offset, text.size()));
  co_return text.copy(out.data(), out.size());
}
```

`out` is memory that the kernel takes the data from directly. Fill all of it,
unless the file ends before that: the kernel takes a short read for the end of
the file.

A file system whose data is in other files takes a `fusewire::ReadTransfer`
there, and gives what `co_await out.ReadFrom(fd, offset)` gives. From Linux 7.3
on the kernel then reads that file into the program's memory, or into its cache,
with no copy in between. The [loopback](/examples/loopback/loopback.cc) does so.

## Listing the directory

`Readdir` is a generator: it gives the entries one at a time with `co_yield`.

```cpp
  constexpr std::array<DirEntry, 3> kEntries = {{
      {.name = ".", .ino = kRootId, .mode = S_IFDIR, .next_offset = 1},
      {.name = "..", .ino = kRootId, .mode = S_IFDIR, .next_offset = 2},
      {.name = kName, .ino = kGreetingId, .mode = S_IFREG, .next_offset = 3},
  }};
  for (const DirEntry &entry : kEntries) {
    if (entry.next_offset > request.offset) co_yield entry;
  }
  co_return absl::OkStatus();
```

The kernel reads a large directory in several requests. `next_offset` is your
mark for "after this entry". The kernel sends it back as `request.offset`, and 0
the first time.

## A method with a mistake in it

If a method has a wrong argument or result, the program does not compile, and
the compiler says which one it is. A misspelt name is different: to fusewire the
method is not there. So say which methods you mean to have:

```cpp
static_assert(fusewire::ServesOnly<Hello>({"Lookup", "Getattr", "Open", "Read",
                                           "Opendir", "Readdir"}));
```

It is false, and the program does not compile, when a name is in the list and no
such method in the class, or the other way round. So a method that you add goes
into the list too.

## Serving it

The kernel's first message offers what it can do. `Init` chooses from that, and
sets limits. This one lets the kernel send several lookups and reads of one
directory at once, and takes the read-ahead that the kernel suggests:

```cpp
absl::StatusOr<dcfs::InitChoice> Hello::Init(const dcfs::InitOffer &offer) {
  dcfs::InitGrants grants(offer);
  grants.Grant(dcfs::InitFlag::kParallelDirops);
  return dcfs::InitChoice{.grants = grants,
                          .limits = {.max_readahead = offer.max_readahead}};
}
```

`main.cc` puts the parts together. `FileSystemServer` calls the methods of your
class, and keeps the nodes and the open files:

```cpp
  hello::Hello file_system;
  fusewire::FileSystemServer server(file_system, file_system.root());
```

[`ServeMount`](/examples/serve_mount.cc) does the rest, which is the same for
most file systems: it mounts, starts a thread for each CPU, and unmounts at the
end.

## When a method has to wait

The methods run on all of those threads at once. Two rules follow:

- **Protect what they share.** `Hello` needs no lock, because nothing in it
  changes.
- **Never block the thread.** While it waits, every other request that came to
  it waits too. For file I/O, `co_await` a call from
  [ringwork's `syscalls.h`](https://github.com/eatnumber1/ringwork/blob/main/ringwork/syscalls.h),
  which io_uring carries out. For any other call that can block, await
  `co::Blocking(...)`, which has another thread make it.

## Make it your own

fusewire is in no registry of Bazel's, so your `MODULE.bazel` says where it and
the two libraries below it are. Take the three commits from fusewire's own
history: `COMMIT` is fusewire's newest, and its
[MODULE.bazel](/MODULE.bazel) names the other two.

```starlark
module(name = "my_file_system")

bazel_dep(name = "abseil-cpp", version = "20260817.0", repo_name = "absl")
bazel_dep(name = "bedrock")
bazel_dep(name = "fusewire")
bazel_dep(name = "ringwork")
bazel_dep(name = "rules_cc", version = "0.2.25")

git_override(
    module_name = "fusewire",
    commit = "COMMIT",
    remote = "https://github.com/eatnumber1/fusewire.git",
)

git_override(
    module_name = "bedrock",
    commit = "COMMIT_OF_BEDROCK",
    remote = "https://github.com/eatnumber1/bedrock.git",
)

git_override(
    module_name = "ringwork",
    commit = "COMMIT_OF_RINGWORK",
    remote = "https://github.com/eatnumber1/ringwork.git",
)

# The compiler. Without these lines Bazel takes the machine's.
llvm = use_extension("@bedrock//third_party/llvm:toolchain.bzl", "toolchain")
use_repo(llvm, "llvm_toolchain")

register_toolchains("@llvm_toolchain//:all")
```

Copy `.bazelversion` too. Then copy `serve_mount.cc` and `serve_mount.h` into a
directory `examples`, and `hello.cc`, `hello.h` and `main.cc` into
`examples/hello`. The `BUILD.bazel` files here are for this repository. Yours is
this one, in `examples`:

```starlark
load("@rules_cc//cc:defs.bzl", "cc_binary")

cc_binary(
    name = "hello",
    srcs = [
        "hello/hello.cc",
        "hello/hello.h",
        "hello/main.cc",
        "serve_mount.cc",
        "serve_mount.h",
    ],
    deps = [
        "@absl//absl/base:nullability",
        "@absl//absl/cleanup",
        "@absl//absl/functional:function_ref",
        "@absl//absl/status",
        "@absl//absl/status:status_macros",
        "@absl//absl/status:statusor",
        "@absl//absl/strings:str_format",
        "@absl//absl/time",
        "@bedrock//bedrock:blocking_pool",
        "@bedrock//bedrock:span_of",
        "@bedrock//bedrock:status",
        "@bedrock//bedrock:syscalls",
        "@fusewire//fusewire:connection",
        "@fusewire//fusewire:file_system",
        "@fusewire//fusewire:file_system_server",
        "@fusewire//fusewire:fuse_mount",
        "@fusewire//fusewire:fuse_wire",
        "@fusewire//fusewire:init_choice",
        "@fusewire//fusewire:kernel_ring",
        "@fusewire//fusewire:linux_uapi_fuse",
        "@fusewire//fusewire:node_ref",
        "@fusewire//fusewire:ring_slot",
        "@ringwork//ringwork:co",
    ],
)
```

`bazel build //examples:hello` builds it. Then change it a step at a time:

1. Add a second file. `Lookup`, `Open` and `Readdir` each have to tell the two
   apart, and `Open` can do so by its node.
2. Let root write to the file. The text moves to the node, with a lock, because
   every open has to see the same one, and the open file points to the node. Add
   `Write`, `Setattr` and `Fsync`, have `Lookup` and `Getattr` give the text's
   size at that moment, and take `MS_RDONLY` out of `main.cc`. Other users can
   write only if the mode lets them. The three names go into the `static_assert`
   too.
3. Let files be made and deleted, with `Create` and `Unlink`.

For a whole file system, read [`//examples/loopback`](/examples/loopback/loopback.cc).
It serves an existing directory with every operation, and the comments of
[`file_system.h`](/fusewire/file_system.h) say what each method must do.
[DESIGN.md](/DESIGN.md) says why fusewire is built as it is.
