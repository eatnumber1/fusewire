// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How fast is a file system on fusewire? This runs the same operations on one
// directory in five ways: on the directory itself ("source"), through the
// loopback file system of //examples/loopback, and through passthrough_hp,
// libfuse's high-performance example, which serves over io_uring too. Each of
// the two serves once with FUSE passthrough ("fusewire_passthrough",
// "libfuse_passthrough"), with which the kernel reads and writes without the
// server, and once without ("fusewire", "libfuse").
//
//   loopback_bench LOOPBACK LOOPBACK_BY_SERVER PASSTHROUGH_HP DIRECTORY
//       [--benchmark_...]
//
// It makes its files in a new directory in DIRECTORY, and removes them. It runs
// as root on a machine with /sys/module/fuse/parameters/enable_uring on.
// README.md says how to compare two servers with it.
//
// Without passthrough every operation reaches the server: neither lets the
// kernel keep attributes or names, and reads and writes pass the kernel's cache
// by (O_DIRECT). What they reach in the source is in memory.

#include <benchmark/benchmark.h>
#include <fcntl.h>
#include <linux/stat.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/proc_file.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/files.h"
#include "bedrock/thread.h"
#include "bedrock/whole_file.h"
#include "fusewire/ring_threads.h"
#include "test/qemu/guest/daemon_mount.h"
#include "test/qemu/guest/guest.h"

namespace {

namespace syscalls = ::bedrock::syscalls;
using ::bedrock::DirFd;
using ::bedrock::FileDescriptor;

// chosen: the usual ones.
constexpr mode_t kDirectoryMode = 0755;
// chosen: as above.
constexpr mode_t kFileMode = 0644;
// IEC 80000-13.
constexpr size_t kKiB = 1024;
// IEC 80000-13.
constexpr size_t kMiB = 1024 * kKiB;
// What O_DIRECT wants of a buffer: the block size of the common disks.
constexpr size_t kAlignment = 4 * kKiB;
// chosen: the largest request of either server.
constexpr size_t kLargeBytes = kMiB;
// chosen: a page of memory on most machines.
constexpr size_t kSmallBytes = 4 * kKiB;
// chosen: many requests of either size, and little enough to stay in memory.
constexpr size_t kFileBytes = 16 * kMiB;

// Where the operations of one benchmark run.
struct Subject {
  std::string name;
  std::string directory;
  // Of a file for reads and writes: O_DIRECT where a server gets them, so that
  // it gets each. None where the source does, which would read the disk.
  int transfer_flags = 0;
};

// The CPU of the thread that runs `state`: one of its own, as far as there are
// enough. Either server has a thread for each CPU, which serves that CPU's
// requests.
using Cpus = std::vector<fusewire::RingThread>;
cpu_set_t CpuOf(const benchmark::State &state, const Cpus &cpus) {
  auto thread = static_cast<size_t>(state.thread_index());
  return fusewire::OnlyCpu(cpus[thread % cpus.size()].cpu);
}

// Each thread has a file of its own.
std::string FileOf(const Subject &subject, int thread) {
  return absl::StrCat(subject.directory, "/file", thread);
}

// Memory that O_DIRECT takes.
class Buffer {
 public:
  explicit Buffer(size_t size) : memory_(size + kAlignment, 'x') {
    void *start = memory_.data();
    size_t space = memory_.size();
    std::align(kAlignment, size, start, space);
    bytes_ = std::span(memory_).subspan(memory_.size() - space, size);
  }
  Buffer(const Buffer &) = delete;
  Buffer &operator=(const Buffer &) = delete;
  Buffer(Buffer &&) = delete;
  Buffer &operator=(Buffer &&) = delete;
  ~Buffer() = default;

  std::span<char> bytes() const { return bytes_; }

 private:
  std::vector<char> memory_;
  std::span<char> bytes_;
};

// The file that `thread` reads and writes. Its flags come after the open:
// libfuse's example opens the source with those of the open, and would read the
// disk with O_DIRECT.
absl::StatusOr<FileDescriptor> OpenForTransfer(const Subject &subject,
                                               int thread) {
  ASSIGN_OR_RETURN(FileDescriptor file,
                   syscalls::open(FileOf(subject, thread), O_RDWR));
  RETURN_IF_ERROR(syscalls::fcntl<F_SETFL>(file, subject.transfer_flags));
  return file;
}

// Calls `operation` with 0, 1 and so on until `state` has enough.
template <typename Operation>
absl::Status Repeat(benchmark::State &state, Operation operation) {
  size_t done = 0;
  for (auto _ : state) RETURN_IF_ERROR(operation(done++));
  state.SetItemsProcessed(state.iterations());
  return absl::OkStatus();
}

// Asks for the attributes of an open file: the smallest request.
absl::Status AskAttributes(const FileDescriptor &file) {
  return syscalls::statx(file, "", AT_EMPTY_PATH | AT_STATX_FORCE_SYNC,
                         STATX_BASIC_STATS)
      .status();
}

absl::Status GetAttributes(benchmark::State &state, const Subject &subject) {
  ASSIGN_OR_RETURN(
      FileDescriptor file,
      syscalls::open(FileOf(subject, state.thread_index()), O_RDONLY));
  return Repeat(state, [&](size_t) { return AskAttributes(file); });
}

absl::Status OpenAndClose(benchmark::State &state, const Subject &subject) {
  std::string path = FileOf(subject, state.thread_index());
  return Repeat(
      state, [&](size_t) { return syscalls::open(path, O_RDONLY).status(); });
}

absl::Status LookUpMissing(benchmark::State &state, const Subject &subject) {
  std::string path = absl::StrCat(FileOf(subject, state.thread_index()), "no");
  return Repeat(state, [&](size_t) {
    absl::Status found = syscalls::faccessat(DirFd::kCwd, path, F_OK, 0);
    return absl::IsNotFound(found) ? absl::OkStatus() : found;
  });
}

// libfuse's example looks a name up in the source once more before it unlinks
// it (sfs_unlink, without a timeout for attributes).
absl::Status CreateAndUnlink(benchmark::State &state, const Subject &subject) {
  std::string path = absl::StrCat(FileOf(subject, state.thread_index()), "new");
  return Repeat(state, [&](size_t) -> absl::Status {
    RETURN_IF_ERROR(
        syscalls::open(path, O_WRONLY | O_CREAT | O_EXCL, kFileMode).status());
    return syscalls::unlink(path);
  });
}

// Reads or writes a file from its start to its end, again and again, `size`
// bytes at a time.
enum class Direction { kRead, kWrite };
absl::Status Transfer(benchmark::State &state, const Subject &subject,
                      Direction direction, size_t size) {
  ASSIGN_OR_RETURN(FileDescriptor file,
                   OpenForTransfer(subject, state.thread_index()));
  Buffer buffer(size);
  std::span<char> bytes = buffer.bytes();
  RETURN_IF_ERROR(Repeat(state, [&](size_t done) -> absl::Status {
    auto at = static_cast<off_t>(done * size % kFileBytes);
    absl::StatusOr<size_t> moved =
        direction == Direction::kRead
            ? syscalls::pread(file, bytes.data(), size, at)
            : syscalls::pwrite(file, bytes.data(), size, at);
    RETURN_IF_ERROR(moved.status());
    if (*moved != size) {
      return bedrock::InternalErrorBuilder() << "moved " << *moved << " bytes";
    }
    return absl::OkStatus();
  }));
  state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(size));
  return absl::OkStatus();
}

// Writes `file` and has it stored, until `stop`. `result` says how that went.
void KeepSyncing(const FileDescriptor &file, const std::atomic<bool> &stop,
                 absl::Status &result) {
  while (!stop && result.ok()) {
    result.Update(syscalls::pwrite(file, "x", 1, 0).status());
    result.Update(syscalls::fsync(file));
  }
}

// As GetAttributes, while another thread on the same CPU waits for the disk
// most of the time: does a request that waits hold up one that need not?
absl::Status GetAttributesWhileSyncing(benchmark::State &state,
                                       const Subject &subject,
                                       const Cpus &cpus) {
  std::string path = FileOf(subject, state.thread_index());
  ASSIGN_OR_RETURN(FileDescriptor file, syscalls::open(path, O_RDONLY));
  ASSIGN_OR_RETURN(FileDescriptor synced,
                   syscalls::open(absl::StrCat(path, "synced"),
                                  O_WRONLY | O_CREAT, kFileMode));
  std::atomic<bool> stop = false;
  absl::Status syncing = absl::OkStatus();
  absl::Status asked = absl::OkStatus();
  {
    ASSIGN_OR_RETURN(bedrock::Thread syncer,
                     bedrock::Thread::Start(
                         {.name = "syncer", .affinity = CpuOf(state, cpus)},
                         [&] { KeepSyncing(synced, stop, syncing); }));
    asked = Repeat(state, [&](size_t) { return AskAttributes(file); });
    stop = true;
  }
  asked.Update(syncing);
  return asked;
}

// Declares the benchmark `name` on each of `subjects`, by one thread and by one
// for each CPU.
template <typename Run>
void Register(std::string_view name, const std::vector<Subject> &subjects,
              const Cpus &cpus, Run run) {
  for (const Subject &subject : subjects) {
    auto *made = benchmark::RegisterBenchmark(
        absl::StrCat(name, "/", subject.name),
        [&subject, &cpus, run](benchmark::State &state) {
          absl::Status ran = syscalls::sched_setaffinity(0, CpuOf(state, cpus));
          if (ran.ok()) ran = run(state, subject);
          if (!ran.ok()) state.SkipWithError(ran.ToString());
        });
    made->UseRealTime()->Threads(1);
    if (cpus.size() > 1) made->Threads(static_cast<int>(cpus.size()));
  }
}

void RegisterAll(const std::vector<Subject> &subjects, const Cpus &cpus) {
  Register("GetAttributes", subjects, cpus,
           [](auto &...args) { return GetAttributes(args...); });
  Register("GetAttributesWhileSyncing", subjects, cpus, [&cpus](auto &...args) {
    return GetAttributesWhileSyncing(args..., cpus);
  });
  Register("OpenAndClose", subjects, cpus,
           [](auto &...args) { return OpenAndClose(args...); });
  Register("LookUpMissing", subjects, cpus,
           [](auto &...args) { return LookUpMissing(args...); });
  Register("CreateAndUnlink", subjects, cpus,
           [](auto &...args) { return CreateAndUnlink(args...); });
  auto transfer = [&](std::string_view name, Direction direction, size_t size) {
    Register(name, subjects, cpus, [direction, size](auto &...args) {
      return Transfer(args..., direction, size);
    });
  };
  transfer("Read4KiB", Direction::kRead, kSmallBytes);
  transfer("Write4KiB", Direction::kWrite, kSmallBytes);
  transfer("Read1MiB", Direction::kRead, kLargeBytes);
  transfer("Write1MiB", Direction::kWrite, kLargeBytes);
}

// The directories of a run.
struct Place {
  std::string source;
  std::string fusewire;
  std::string fusewire_passthrough;
  std::string libfuse;
  std::string libfuse_passthrough;
};

// Makes them in `root`, and a file in the source for each of `threads`.
absl::StatusOr<Place> MakePlace(std::string_view root, size_t threads) {
  Place place = {
      .source = absl::StrCat(root, "/source"),
      .fusewire = absl::StrCat(root, "/fusewire"),
      .fusewire_passthrough = absl::StrCat(root, "/fusewire_passthrough"),
      .libfuse = absl::StrCat(root, "/libfuse"),
      .libfuse_passthrough = absl::StrCat(root, "/libfuse_passthrough")};
  for (const std::string &directory :
       {place.source, place.fusewire, place.fusewire_passthrough, place.libfuse,
        place.libfuse_passthrough}) {
    RETURN_IF_ERROR(syscalls::mkdir(directory, kDirectoryMode));
  }
  std::string contents(kFileBytes, 'x');
  for (size_t i = 0; i < threads; ++i) {
    RETURN_IF_ERROR(
        dcfs::WriteFile(absl::StrCat(place.source, "/file", i), contents));
  }
  return place;
}

using Server = std::unique_ptr<dcfs::DaemonMount> absl_nonnull;

absl::StatusOr<Server> StartFusewire(const std::string &program,
                                     const std::string &source,
                                     const std::string &mountpoint) {
  return dcfs::DaemonMount::Start({.program = program,
                                   .argv = {"loopback", source, mountpoint},
                                   .type = "fuse.loopback",
                                   .mountpoint = mountpoint});
}

// Whether the process `pid` has a thread that serves a ring, as libfuse calls
// them. It serves over /dev/fuse, and only logs it, when it cannot over a ring.
absl::StatusOr<bool> HasRingThread(pid_t pid) {
  std::string tasks = absl::StrCat("/proc/", pid, "/task");
  ASSIGN_OR_RETURN(std::vector<std::string> threads,
                   bedrock::ListDirectory(tasks));
  for (const std::string &thread : threads) {
    ASSIGN_OR_RETURN(std::string name, bedrock::ReadProcFile(absl::StrCat(
                                           tasks, "/", thread, "/comm")));
    if (name.starts_with("fuse-ring-")) return true;
  }
  return false;
}

absl::StatusOr<Server> StartLibfuse(const std::string &program,
                                    const std::string &source,
                                    const std::string &mountpoint,
                                    bool passthrough) {
  std::vector<std::string> argv = {"passthrough_hp", "--foreground",
                                   "--nocache"};
  if (!passthrough) argv.emplace_back("--nopassthrough");
  argv.insert(argv.end(), {"-o", "io_uring", source, mountpoint});
  ASSIGN_OR_RETURN(Server server,
                   dcfs::DaemonMount::Start({.program = program,
                                             .argv = std::move(argv),
                                             .type = "fuse",
                                             .mountpoint = mountpoint}));
  ASSIGN_OR_RETURN(pid_t pid, server->Running());
  ASSIGN_OR_RETURN(bool ring, HasRingThread(pid));
  if (!ring) {
    return bedrock::FailedPreconditionErrorBuilder()
           << "libfuse does not serve over io_uring";
  }
  return server;
}

// Whether the server of `subject` has extended attributes. The kernel asks one
// that has them for security.capability before each write, unless it was
// granted FUSE_HANDLE_KILLPRIV_V2.
absl::Status RequireExtendedAttributes(const Subject &subject) {
  std::array<char, 1> value = {};
  absl::Status got = syscalls::getxattr(FileOf(subject, 0), "user.none",
                                        value.data(), value.size())
                         .status();
  if (bedrock::StatusToErrno(got) == ENODATA) return absl::OkStatus();
  return bedrock::FailedPreconditionErrorBuilder()
         << subject.name << " has no extended attributes: " << got;
}

// Whether the kernel reads the files of `subject` in the source `source` by
// itself: then a mapping has the source's own pages. A server whose files the
// kernel does not take, such as those of an overlayfs, serves them without
// saying so, and what is measured would be the kernel's cache of the mount.
absl::Status RequirePassthrough(const Subject &subject, const Subject &source) {
  constexpr char kBefore = 'x';
  constexpr char kAfter = 'y';
  ASSIGN_OR_RETURN(FileDescriptor direct,
                   syscalls::open(FileOf(source, 0), O_RDWR));
  ASSIGN_OR_RETURN(FileDescriptor file,
                   syscalls::open(FileOf(subject, 0), O_RDWR));
  RETURN_IF_ERROR(bedrock::BackingPwrite(direct, &kBefore, 1, 0).status());
  ASSIGN_OR_RETURN(void *mapped,
                   syscalls::mmap(nullptr, 1, PROT_READ, MAP_SHARED, file, 0));
  absl::Cleanup unmap = [mapped] {
    bedrock::LogIfFailed(syscalls::munmap(mapped, 1), "a page is left mapped");
  };
  const volatile char &first = *static_cast<const volatile char *>(mapped);
  char before = first;
  RETURN_IF_ERROR(bedrock::BackingPwrite(direct, &kAfter, 1, 0).status());
  char after = first;
  if (before == kBefore && after == kAfter) return absl::OkStatus();
  return bedrock::FailedPreconditionErrorBuilder()
         << subject.name << " has no passthrough";
}

// A new directory in `parent`, as the mount table will name it.
absl::StatusOr<std::string> MakeRoot(const std::string &parent) {
  ASSIGN_OR_RETURN(std::string real, syscalls::realpath(parent));
  // What the table escapes (fs/proc_namespace.c, mangle).
  if (real.find_first_of(" \t\n\\#") != std::string::npos) {
    return bedrock::InvalidArgumentErrorBuilder()
           << real << " has a character that the mount table escapes";
  }
  return bedrock::MakeTempDirectory(real, "loopback_bench.");
}

absl::Status Run(std::span<const std::string> args) {
  // chosen: those that the usage names.
  constexpr size_t kArgs = 4;
  if (args.size() != kArgs) {
    return bedrock::InvalidArgumentErrorBuilder()
           << "wants LOOPBACK LOOPBACK_BY_SERVER PASSTHROUGH_HP DIRECTORY";
  }
  const std::string &loopback = args[0];
  const std::string &by_server = args[1];
  const std::string &passthrough_hp = args[2];
  ASSIGN_OR_RETURN(Cpus cpus, fusewire::RingThreadsHere());
  // One for each CPU: a single thread has the queues of CPUs that are not
  // there.
  std::erase_if(cpus, [](const fusewire::RingThread &planned) {
    return planned.threads == 1;
  });
  ASSIGN_OR_RETURN(std::string root, MakeRoot(args.back()));
  absl::Cleanup remove = [&root] { bedrock::RemoveAll(root); };
  ASSIGN_OR_RETURN(Place place, MakePlace(root, cpus.size()));
  ASSIGN_OR_RETURN(Server fusewire,
                   StartFusewire(by_server, place.source, place.fusewire));
  ASSIGN_OR_RETURN(
      Server fusewire_passthrough,
      StartFusewire(loopback, place.source, place.fusewire_passthrough));
  ASSIGN_OR_RETURN(Server libfuse,
                   StartLibfuse(passthrough_hp, place.source, place.libfuse,
                                /*passthrough=*/false));
  ASSIGN_OR_RETURN(
      Server libfuse_passthrough,
      StartLibfuse(passthrough_hp, place.source, place.libfuse_passthrough,
                   /*passthrough=*/true));
  std::vector<Subject> subjects = {
      {.name = "source", .directory = place.source},
      {.name = "fusewire",
       .directory = place.fusewire,
       .transfer_flags = O_DIRECT},
      {.name = "fusewire_passthrough", .directory = place.fusewire_passthrough},
      {.name = "libfuse",
       .directory = place.libfuse,
       .transfer_flags = O_DIRECT},
      {.name = "libfuse_passthrough", .directory = place.libfuse_passthrough}};
  for (const Subject &subject : subjects) {
    RETURN_IF_ERROR(RequireExtendedAttributes(subject));
  }
  for (const Subject &subject : subjects) {
    if (!subject.name.ends_with("_passthrough")) continue;
    RETURN_IF_ERROR(RequirePassthrough(subject, subjects.front()));
  }
  RegisterAll(subjects, cpus);
  benchmark::RunSpecifiedBenchmarks();
  for (const Server &server :
       {std::cref(fusewire), std::cref(fusewire_passthrough),
        std::cref(libfuse), std::cref(libfuse_passthrough)}) {
    RETURN_IF_ERROR(server->Unmount());
  }
  return absl::OkStatus();
}

}  // namespace

int main(int argc, char *argv[]) {
  benchmark::Initialize(&argc, argv);
  std::span<char *> words =
      bedrock::SpanOf(argv, static_cast<size_t>(argc)).subspan(1);
  std::vector<std::string> args(words.begin(), words.end());
  if (absl::Status run = Run(args); !run.ok()) {
    absl::FPrintF(stderr, "loopback_bench: %v\n", run);
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
