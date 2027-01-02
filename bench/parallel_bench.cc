// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "bench/parallel_bench.h"

// include-cleaner attributes the clocks to this header.
#include <bits/time.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <linux/stat.h>
#include <sched.h>
#include <sys/mount.h>  // IWYU pragma: keep (MNT_DETACH)
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/fixed_array.h"
#include "absl/functional/any_invocable.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/strip.h"
#include "absl/synchronization/blocking_counter.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/cpu_set.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/thread.h"
#include "fusewire/connection.h"
#include "fusewire/file_system.h"
#include "fusewire/file_system_server.h"
#include "fusewire/fuse_mount.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "fusewire/kernel_ring.h"
#include "fusewire/node_ref.h"
#include "fusewire/ring_threads.h"
#include "ringwork/co.h"
#include "ringwork/status_macros.h"

namespace parallel_bench {
namespace {

namespace syscalls = ::bedrock::syscalls;
using ::bedrock::FileDescriptor;

constexpr uint64_t kRoot = FUSE_ROOT_ID;
// chosen: the usual ones.
constexpr mode_t kDirectoryMode = S_IFDIR | 0755;
// chosen: as above.
constexpr mode_t kFileMode = S_IFREG | 0644;
// What the kernel gives each link.
constexpr mode_t kLinkMode = S_IFLNK | 0777;
constexpr std::string_view kMade = "made";

// The tree.

// A node's number in NodesOf has its directory's number in the upper bits, so
// that the empty store finds a name without a table.
constexpr int kDirectoryBits = 20;
constexpr uint64_t kOfLinks = uint64_t{1} << (kDirectoryBits - 1);
// Above all of NodesOf.
constexpr uint64_t kFirstMade = uint64_t{1} << (2 * kDirectoryBits);

uint64_t NodeIn(uint64_t directory, std::string_view prefix, uint64_t number) {
  return directory << kDirectoryBits | (prefix == "link" ? kOfLinks : 0) |
         number;
}

struct stat AttrOf(uint64_t node, mode_t mode) {
  struct stat attr = {};
  attr.st_ino = node;
  attr.st_mode = mode;
  attr.st_nlink = 1;
  return attr;
}

// The empty store.

class NoReader final : public Store::Reader {};

class EmptyStore final : public Store {
 public:
  explicit EmptyStore(const Tree &tree) {
    std::vector<TreeNode> nodes = NodesOf(tree);
    for (const TreeNode &node : nodes) {
      if (node.parent == kRoot) directories_.push_back(node);
      if (node.parent == kRoot && node.name == "list0") listed_in_ = node.node;
    }
    for (const TreeNode &node : nodes) {
      if (node.parent == listed_in_) listed_.push_back(node);
    }
  }

  absl::StatusOr<absl_nonnull std::unique_ptr<Reader>> MakeReader() override {
    return std::make_unique<NoReader>();
  }
  absl::Status GetAttr(Reader & /*reader*/, uint64_t node,
                       struct stat &attr) override {
    attr = AttrOf(node, ModeOf(node));
    return absl::OkStatus();
  }
  absl::StatusOr<uint64_t> Lookup(Reader & /*reader*/, uint64_t parent,
                                  std::string_view name,
                                  struct stat &attr) override {
    if (parent == kRoot) {
      for (const TreeNode &each : directories_) {
        if (each.name != name) continue;
        attr = AttrOf(each.node, kDirectoryMode);
        return each.node;
      }
      return bedrock::ErrnoToStatus(ENOENT, name);
    }
    std::string_view number = name;
    std::string_view prefix = "file";
    if (!absl::ConsumePrefix(&number, prefix)) {
      prefix = "link";
      if (!absl::ConsumePrefix(&number, prefix)) {
        return bedrock::ErrnoToStatus(ENOENT, name);
      }
    }
    uint64_t index = 0;
    if (!absl::SimpleAtoi(number, &index)) {
      return bedrock::ErrnoToStatus(ENOENT, name);
    }
    uint64_t node = NodeIn(parent, prefix, index);
    attr = AttrOf(node, ModeOf(node));
    return node;
  }
  absl::StatusOr<std::string> ReadLink(Reader & /*reader*/,
                                       uint64_t /*node*/) override {
    return "target";
  }
  // Every directory has the entries of the first one.
  absl::Status List(Reader & /*reader*/, uint64_t /*directory*/,
                    uint64_t offset, AddEntry add) override {
    for (size_t i = offset; i < listed_.size(); ++i) {
      const TreeNode &node = listed_[i];
      if (!add(node.name, node.node, node.mode, i + 1)) break;
    }
    return absl::OkStatus();
  }
  absl::StatusOr<uint64_t> Make(uint64_t /*parent*/, std::string_view /*name*/,
                                struct stat &attr) override {
    uint64_t node = made_++;
    attr = AttrOf(node, kFileMode);
    return node;
  }
  absl::Status Sync(uint64_t /*directory*/) override {
    return absl::OkStatus();
  }

 private:
  static mode_t ModeOf(uint64_t node) {
    if (node < kOfLinks) return kDirectoryMode;
    if (node >= kFirstMade) return kFileMode;
    return (node & kOfLinks) != 0 ? kLinkMode : kFileMode;
  }

  std::vector<TreeNode> directories_;
  uint64_t listed_in_ = 0;
  std::vector<TreeNode> listed_;
  // Of the writer alone, of which there is one.
  uint64_t made_ = kFirstMade;
};

// The file system.

// What two CPUs do not share, on the machines that we have.
constexpr size_t kCacheLine = 64;

// The readers of a CPU that no request uses. Its threads are alone with it, so
// its lock is free unless the kernel takes the CPU from one of them.
struct alignas(kCacheLine) CpuReaders {
  absl::Mutex mutex;
  std::vector<absl_nonnull std::unique_ptr<Store::Reader>> free
      ABSL_GUARDED_BY(mutex);
};

template <typename Call>
co::Co<std::invoke_result_t<Call &>> CallOnPool(Call call) {
  std::optional<std::invoke_result_t<Call &>> result;
  absl::StatusOr<int> called = co_await co::Blocking([&] {
    result.emplace(call());
    return 0;
  });
  if (!called.ok()) co_return called.status();
  if (!result.has_value()) co_return absl::InternalError("call was not made");
  co_return *std::move(result);
}

// `co_await OnPool(call)` gives what `call` gives, which may block.
template <typename Call>
auto OnPool(Call call) {
  return co::Shielded(CallOnPool(std::move(call)));
}

// The entries of one reply.
class Listing {
 public:
  struct Listed {
    std::string name;
    uint64_t node = 0;
    mode_t mode = 0;
    uint64_t next_offset = 0;
  };

  explicit Listing(size_t room) : room_(room) {}

  // As AddEntry.
  bool Add(std::string_view name, uint64_t node, mode_t mode,
           uint64_t next_offset) {
    size_t size = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + name.size());
    if (size > room_) return false;
    room_ -= size;
    entries_.push_back({.name = std::string(name),
                        .node = node,
                        .mode = mode,
                        .next_offset = next_offset});
    return true;
  }
  const std::vector<Listed> &entries() const { return entries_; }

 private:
  size_t room_;
  std::vector<Listed> entries_;
};

class StoreFiles {
  // Before its uses, which need its type.
  // What `read` gives with a reader that no other call uses.
  template <typename Read>
  auto WithReader(Read read) {
    CpuReaders &readers = readers_[static_cast<size_t>(sched_getcpu())];
    absl_nonnull std::unique_ptr<Store::Reader> reader = [&] {
      absl::MutexLock lock(readers.mutex);
      absl_nonnull std::unique_ptr<Store::Reader> taken =
          std::move(readers.free.back());
      readers.free.pop_back();
      return taken;
    }();
    auto result = read(*reader);
    absl::MutexLock lock(readers.mutex);
    readers.free.push_back(std::move(reader));
    return result;
  }

 public:
  struct Node {
    uint64_t id = 0;
  };
  struct OpenFile {
    uint64_t node = 0;
  };
  using Header = fusewire::Header;
  using Entry = fusewire::Entry<Node>;
  using Opened = fusewire::Opened<OpenFile>;
  using Created = fusewire::Created<Node, OpenFile>;

  StoreFiles(Store &store, size_t possible_cpus)
      : store_(store), readers_(possible_cpus) {}

  // Before the mount is served.
  absl::Status MakeReaders(std::span<const fusewire::RingThread> plan) {
    for (const fusewire::RingThread &planned : plan) {
      CpuReaders &readers = readers_[static_cast<size_t>(planned.cpu)];
      for (size_t i = 0; i < planned.threads; ++i) {
        ASSIGN_OR_RETURN(absl_nonnull std::unique_ptr<Store::Reader> made,
                         store_.MakeReader());
        absl::MutexLock lock(readers.mutex);
        readers.free.push_back(std::move(made));
      }
    }
    return absl::OkStatus();
  }

  Node &root() { return root_; }

  static absl::StatusOr<dcfs::InitChoice> Init(const dcfs::InitOffer &offer) {
    // chosen: more closes than the writer can have under way.
    constexpr uint16_t kCloses = 64;
    return dcfs::InitChoice{.grants = dcfs::InitGrants(offer),
                            .limits = {.max_background = kCloses}};
  }

  co::Co<absl::StatusOr<Entry>> Lookup(const Header & /*header*/, Node &parent,
                                       const dcfs::LookupRequest &request) {
    struct stat attr = {};
    absl::StatusOr<uint64_t> node = WithReader([&](Store::Reader &reader) {
      return store_.Lookup(reader, parent.id, request.name, attr);
    });
    CO_RETURN_IF_ERROR(node.status());
    co_return EntryOf(*node, attr);
  }

  co::Co<absl::StatusOr<fusewire::AttrReply>> Getattr(
      const Header & /*header*/, Node &node, OpenFile *absl_nullable /*file*/,
      const dcfs::GetattrRequest & /*request*/) {
    fusewire::AttrReply reply;
    CO_RETURN_IF_ERROR(WithReader([&](Store::Reader &reader) {
      return store_.GetAttr(reader, node.id, reply.attr);
    }));
    co_return reply;
  }

  co::Co<absl::StatusOr<size_t>> Readlink(
      const Header & /*header*/, Node &node,
      const dcfs::ReadlinkRequest & /*request*/, std::span<char> out) {
    absl::StatusOr<std::string> target = WithReader([&](Store::Reader &reader) {
      return store_.ReadLink(reader, node.id);
    });
    CO_RETURN_IF_ERROR(target.status());
    co_return target->copy(out.data(), out.size());
  }

  static co::Co<absl::StatusOr<Opened>> Opendir(
      const Header & /*header*/, Node &node,
      const dcfs::OpendirRequest & /*request*/) {
    co_return Opened{.file = std::make_unique<OpenFile>(node.id)};
  }

  co::Generator<fusewire::DirEntry> Readdir(
      const Header & /*header*/, OpenFile &file,
      const dcfs::ReaddirRequest &request) {
    Listing listing(request.size);
    absl::Status done = WithReader([&](Store::Reader &reader) {
      return store_.List(reader, file.node, request.offset,
                         [&](std::string_view name, uint64_t node, mode_t mode,
                             uint64_t next_offset) {
                           return listing.Add(name, node, mode, next_offset);
                         });
    });
    for (const Listing::Listed &each : listing.entries()) {
      co_yield fusewire::DirEntry{.name = each.name,
                                  .ino = each.node,
                                  .mode = each.mode,
                                  .next_offset = each.next_offset};
    }
    co_return done;
  }

  co::Co<absl::StatusOr<Created>> Create(const Header & /*header*/,
                                         Node &parent,
                                         const dcfs::CreateRequest &request) {
    struct stat attr = {};
    CO_ASSIGN_OR_RETURN(uint64_t node, co_await OnPool([&] {
                          return store_.Make(parent.id, request.name, attr);
                        }));
    co_return Created{
        .entry = EntryOf(node, attr),
        .open = {.file = std::make_unique<OpenFile>(node), .no_flush = true}};
  }

  co::Co<absl::Status> Fsyncdir(const Header & /*header*/, OpenFile &file,
                                const dcfs::FsyncdirRequest & /*request*/) {
    co_return co_await OnPool([&] { return store_.Sync(file.node); });
  }

 private:
  static Entry EntryOf(uint64_t node, const struct stat &attr) {
    return {.id = node,
            .node = fusewire::MakeNode<Node>(node),
            .attr = attr,
            .entry_timeout = {},
            .attr_timeout = {}};
  }

  Store &store_;
  Node root_ = {.id = kRoot};
  // By the number of the CPU.
  std::vector<CpuReaders> readers_;
};
static_assert(fusewire::ServesOnly<StoreFiles>({"Lookup", "Getattr", "Readlink",
                                                "Opendir", "Readdir", "Create",
                                                "Fsyncdir"}));

// The mount.

cpu_set_t MaskOf(std::span<const int> cpus) {
  bedrock::CpuSetWords words = {};
  for (int cpu : cpus) {
    auto one = std::bit_cast<bedrock::CpuSetWords>(bedrock::CpuSetOf(cpu));
    for (size_t i = 0; i < words.size(); ++i) words.at(i) |= one.at(i);
  }
  return std::bit_cast<cpu_set_t>(words);
}

// The CPUs that this thread may use.
absl::StatusOr<std::vector<int>> CpusHere() {
  ASSIGN_OR_RETURN(std::vector<fusewire::RingThread> plan,
                   fusewire::RingThreadsHere());
  std::vector<int> cpus;
  for (const fusewire::RingThread &planned : plan) {
    // Not one that has the queues of other CPUs.
    if (std::cmp_equal(planned.queues.front(), planned.cpu)) {
      cpus.push_back(planned.cpu);
    }
  }
  return cpus;
}

// A store that is mounted and served.
class Mounted {
 public:
  // By `threads` on each of `cpus`. What the server does beside that, such as
  // what blocks, stays on `cpus` too.
  static absl::StatusOr<absl_nonnull std::unique_ptr<Mounted>> Start(
      Store &store, const std::string &mountpoint, std::span<const int> cpus,
      size_t threads) {
    ASSIGN_OR_RETURN(int possible, fusewire::PossibleCpus());
    ASSIGN_OR_RETURN(cpu_set_t before, syscalls::sched_getaffinity(0));
    RETURN_IF_ERROR(syscalls::sched_setaffinity(0, MaskOf(cpus)));
    absl::Cleanup restore = [&before] {
      bedrock::LogIfFailed(syscalls::sched_setaffinity(0, before),
                           "the CPUs of the thread that measures");
    };
    ASSIGN_OR_RETURN(std::vector<fusewire::RingThread> plan,
                     fusewire::RingThreadsHere());
    for (fusewire::RingThread &planned : plan) {
      planned.threads = std::min(planned.threads, threads);
    }
    ASSIGN_OR_RETURN(FileDescriptor device,
                     syscalls::open(dcfs::kFuseDevice, O_RDWR));
    RETURN_IF_ERROR(fusewire::RequireKernelRing());
    ASSIGN_OR_RETURN(absl_nonnull std::unique_ptr<bedrock::BlockingPool> pool,
                     bedrock::BlockingPool::Create("pool"));
    auto mounted = absl::WrapUnique(
        new Mounted(store, static_cast<size_t>(possible), mountpoint,
                    std::move(device), std::move(pool)));
    RETURN_IF_ERROR(mounted->files_.MakeReaders(plan));
    std::string data =
        dcfs::FuseMountData({}, syscalls::FuseDeviceOption(mounted->device_),
                            syscalls::getuid(), syscalls::getgid());
    RETURN_IF_ERROR(bedrock::BackingMount(
        "parallel_bench", mountpoint, "fuse.parallel_bench", 0, data.c_str()));
    mounted->is_mounted_ = true;
    ASSIGN_OR_RETURN(mounted->connection_,
                     fusewire::Connection::Start(
                         mounted->device_, mountpoint, StoreFiles::Init, plan,
                         mounted->server_, *mounted->pool_));
    return mounted;
  }
  Mounted(const Mounted &) = delete;
  Mounted &operator=(const Mounted &) = delete;
  Mounted(Mounted &&) = delete;
  Mounted &operator=(Mounted &&) = delete;
  ~Mounted() {
    connection_.reset();
    if (!is_mounted_) return;
    bedrock::LogIfFailed(bedrock::BackingUmount2(mountpoint_, MNT_DETACH),
                         "the unmount");
  }

 private:
  Mounted(Store &store, size_t possible_cpus, std::string mountpoint,
          FileDescriptor device,
          absl_nonnull std::unique_ptr<bedrock::BlockingPool> pool)
      : files_(store, possible_cpus),
        server_(files_, files_.root()),
        mountpoint_(std::move(mountpoint)),
        device_(std::move(device)),
        pool_(std::move(pool)) {}

  StoreFiles files_;
  fusewire::FileSystemServer<StoreFiles> server_;
  const std::string mountpoint_;
  const FileDescriptor device_;
  const absl_nonnull std::unique_ptr<bedrock::BlockingPool> pool_;
  bool is_mounted_ = false;
  // Null until it is served. It uses all above.
  absl_nullable std::unique_ptr<fusewire::Connection> connection_;
};

// The programs.

// NOLINTNEXTLINE(misc-include-cleaner): <sys/types.h> has clockid_t
absl::StatusOr<absl::Duration> Clock(clockid_t clock) {
  ASSIGN_OR_RETURN(struct timespec now, syscalls::clock_gettime(clock));
  return absl::DurationFromTimespec(now);
}

enum class Kind { kGetAttr, kLookup, kReadLink, kList };
constexpr std::array kKinds = {Kind::kGetAttr, Kind::kLookup, Kind::kReadLink,
                               Kind::kList};
std::string_view NameOf(Kind kind) {
  switch (kind) {
    case Kind::kGetAttr:
      return "getattr";
    case Kind::kLookup:
      return "lookup";
    case Kind::kReadLink:
      return "readlink";
    case Kind::kList:
      return "list";
  }
}

// What a program did while it was measured.
struct Asked {
  absl::Status status;
  // How long each of its calls took.
  std::vector<absl::Duration> took;
  absl::Duration cpu;
};

// Has all programs begin at once, when each is ready.
class Start {
 public:
  explicit Start(size_t programs) : ready_(static_cast<int>(programs)) {}

  // Of a program: waits for the others. Gives when to stop.
  absl::Duration Ready() {
    ready_.DecrementCount();
    begin_.WaitForNotification();
    return stop_;
  }
  // For a program that there is not.
  void Without() { ready_.DecrementCount(); }

  void AwaitReady() { ready_.Wait(); }
  // After AwaitReady.
  void Begin(absl::Duration stop) {
    stop_ = stop;
    begin_.Notify();
  }

 private:
  absl::BlockingCounter ready_;
  absl::Duration stop_;
  absl::Notification begin_;
};

// Calls `ask` with 0, 1 and so on, until `start` says to stop,
// but at least once.
template <typename Ask>
absl::Status AskUntilStopped(Start &start, absl::Duration length, Asked &asked,
                             Ask ask) {
  // chosen: more than a program can ask for in a second. So the clock sees no
  // vector that grows.
  constexpr double kMostASecond = 500'000;
  asked.took.reserve(
      static_cast<size_t>(absl::ToDoubleSeconds(length) * kMostASecond));
  absl::Duration stop = start.Ready();
  ASSIGN_OR_RETURN(absl::Duration cpu, Clock(CLOCK_THREAD_CPUTIME_ID));
  ASSIGN_OR_RETURN(absl::Duration now, Clock(CLOCK_MONOTONIC));
  for (size_t i = 0;; ++i) {
    RETURN_IF_ERROR(ask(i));
    ASSIGN_OR_RETURN(absl::Duration done, Clock(CLOCK_MONOTONIC));
    asked.took.push_back(done - now);
    now = done;
    if (now >= stop) break;
  }
  ASSIGN_OR_RETURN(asked.cpu, Clock(CLOCK_THREAD_CPUTIME_ID));
  asked.cpu -= cpu;
  return absl::OkStatus();
}

// What a program needs for its requests, which has to be ready before them.
class Asker {
 public:
  static absl::StatusOr<Asker> Open(const Options &options, Kind kind,
                                    size_t program) {
    Asker asker(kind);
    size_t of = program % options.tree.programs;
    std::string directory = absl::StrCat(
        options.mountpoint, kind == Kind::kList ? "/list" : "/own", of);
    if (kind == Kind::kList) {
      ASSIGN_OR_RETURN(FileDescriptor opened,
                       syscalls::open(directory, O_RDONLY | O_DIRECTORY));
      asker.opened_.push_back(std::move(opened));
      return asker;
    }
    bool links = kind == Kind::kReadLink;
    size_t count = links ? options.tree.links : options.tree.files;
    for (size_t i = 0; i < count; ++i) {
      std::string name = absl::StrCat(links ? "link" : "file", i);
      std::string path = absl::StrCat(directory, "/", name);
      if (kind == Kind::kLookup) {
        asker.names_.push_back(std::move(name));
        continue;
      }
      // That sends no OPEN.
      ASSIGN_OR_RETURN(FileDescriptor opened,
                       syscalls::open(path, O_PATH | O_NOFOLLOW));
      asker.opened_.push_back(std::move(opened));
    }
    if (kind == Kind::kLookup) {
      ASSIGN_OR_RETURN(FileDescriptor opened,
                       syscalls::open(directory, O_PATH | O_DIRECTORY));
      asker.opened_.push_back(std::move(opened));
    }
    return asker;
  }

  // How many requests ask for everything once.
  size_t pass() const { return std::max(names_.size(), opened_.size()); }

  absl::Status Ask(size_t i) {
    switch (kind_) {
      case Kind::kGetAttr:
        return bedrock::BackingStatx(opened_[i % opened_.size()], "",
                                     AT_EMPTY_PATH | AT_STATX_FORCE_SYNC,
                                     STATX_BASIC_STATS)
            .status();
      case Kind::kLookup:
        return bedrock::BackingStatx(opened_.front(), names_[i % names_.size()],
                                     AT_SYMLINK_NOFOLLOW | AT_STATX_DONT_SYNC,
                                     STATX_BASIC_STATS)
            .status();
      case Kind::kReadLink:
        return bedrock::BackingReadlinkat(opened_[i % opened_.size()], "",
                                          buffer_.data(), buffer_.size())
            .status();
      case Kind::kList:
        return ListAll();
    }
  }

 private:
  explicit Asker(Kind kind) : kind_(kind), buffer_(kBuffer) {}

  // The C library's for readdir(3).
  static constexpr size_t kBuffer = 32768;

  absl::Status ListAll() {
    RETURN_IF_ERROR(
        bedrock::BackingLseek(opened_.front(), 0, SEEK_SET).status());
    while (true) {
      ASSIGN_OR_RETURN(ssize_t got,
                       bedrock::BackingGetdents64(
                           opened_.front(), buffer_.data(), buffer_.size()));
      if (got == 0) return absl::OkStatus();
    }
  }

  Kind kind_;
  // Files, links, or the one directory.
  std::vector<FileDescriptor> opened_;
  std::vector<std::string> names_;
  std::vector<char> buffer_;
};

// What runs at once.
struct Scene {
  Kind kind = Kind::kGetAttr;
  // Where programs ask, and serving threads answer them.
  std::vector<int> asking;
  // How many programs, in turn on the CPUs of `asking`.
  size_t programs = 1;
  // Of the writer, if there is one.
  std::optional<int> writer = std::nullopt;
  absl::Duration length;
};

absl::Status Read(const Options &options, const Scene &scene, size_t program,
                  Start &start, Asked &asked) {
  absl::StatusOr<Asker> asker = Asker::Open(options, scene.kind, program);
  absl::Status warmed = asker.status();
  if (asker.ok()) {
    for (size_t i = 0; i < asker->pass() && warmed.ok(); ++i) {
      warmed = asker->Ask(i);
    }
  }
  if (!warmed.ok()) {
    start.Ready();
    return warmed;
  }
  return AskUntilStopped(start, scene.length, asked,
                         [&](size_t i) { return asker->Ask(i); });
}

// Of the files that the writer makes: each is new.
class NewNames {
 public:
  std::string Next() { return absl::StrCat("new", used_++); }

 private:
  uint64_t used_ = 0;
};

// Makes files and syncs.
absl::Status Write(const Options &options, const Scene &scene, NewNames &names,
                   Start &start, Asked &asked) {
  std::string directory = absl::StrCat(options.mountpoint, "/", kMade);
  absl::StatusOr<FileDescriptor> opened =
      syscalls::open(directory, O_RDONLY | O_DIRECTORY);
  if (!opened.ok()) {
    start.Ready();
    return opened.status();
  }
  return AskUntilStopped(
      start, scene.length, asked, [&](size_t) -> absl::Status {
        RETURN_IF_ERROR(
            syscalls::open(absl::StrCat(directory, "/", names.Next()),
                           O_WRONLY | O_CREAT | O_EXCL, kFileMode & ACCESSPERMS)
                .status());
        return bedrock::BackingFsync(*opened);
      });
}

// How long the calls of some programs took.
struct Times {
  double a_second = 0;
  absl::Duration median;
  absl::Duration p99;
  absl::Duration p999;
  absl::Duration longest;
};
Times TimesOf(std::vector<absl::Duration> took, absl::Duration length) {
  if (took.empty()) return {};
  // chosen: what people ask of waits.
  constexpr double kMedian = 0.5;
  // chosen: as above.
  constexpr double kP99 = 0.99;
  // chosen: as above.
  constexpr double kP999 = 0.999;
  std::ranges::sort(took);
  auto at = [&](double share) {
    auto index = static_cast<size_t>(share * static_cast<double>(took.size()));
    return took[std::min(index, took.size() - 1)];
  };
  return {.a_second =
              static_cast<double>(took.size()) / absl::ToDoubleSeconds(length),
          .median = at(kMedian),
          .p99 = at(kP99),
          .p999 = at(kP999),
          .longest = took.back()};
}

struct Result {
  Times readers;
  Times writer;
  // For each call of a reader: of the programs, and of all else in this
  // process, which is the server. With a writer that has the writer's too.
  absl::Duration program_cpu;
  absl::Duration server_cpu;
};

absl::StatusOr<Result> Run(const Options &options, const Scene &scene,
                           NewNames &names) {
  absl::FixedArray<Asked> readers(scene.programs);
  Asked writer;
  Start start(scene.programs + (scene.writer.has_value() ? 1 : 0));
  absl::Duration process;
  {
    std::vector<bedrock::Thread> programs;
    auto run = [&](std::string name, int cpu, Asked &asked,
                   absl::AnyInvocable<absl::Status()> body) -> absl::Status {
      ASSIGN_OR_RETURN(
          bedrock::Thread thread,
          bedrock::Thread::Start(
              {.name = std::move(name), .affinity = fusewire::OnlyCpu(cpu)},
              [&asked, run_body = std::move(body)]() mutable {
                asked.status = run_body();
              }));
      programs.push_back(std::move(thread));
      return absl::OkStatus();
    };
    for (size_t i = 0; i < scene.programs; ++i) {
      Asked &asked = readers[i];
      absl::Status started =
          run("reader", scene.asking[i % scene.asking.size()], asked,
              [&, i] { return Read(options, scene, i, start, asked); });
      // The others would wait for it for ever.
      if (!started.ok()) {
        asked.status = started;
        start.Without();
      }
    }
    if (scene.writer.has_value()) {
      absl::Status started = run("writer", *scene.writer, writer, [&] {
        return Write(options, scene, names, start, writer);
      });
      if (!started.ok()) {
        writer.status = started;
        start.Without();
      }
    }
    start.AwaitReady();
    absl::StatusOr<absl::Duration> used = Clock(CLOCK_PROCESS_CPUTIME_ID);
    absl::StatusOr<absl::Duration> now = Clock(CLOCK_MONOTONIC);
    // They wait for this, so it comes before an error.
    start.Begin(now.ok() ? *now + scene.length : absl::ZeroDuration());
    RETURN_IF_ERROR(now.status());
    ASSIGN_OR_RETURN(process, used);
  }
  ASSIGN_OR_RETURN(absl::Duration process_end, Clock(CLOCK_PROCESS_CPUTIME_ID));
  process = process_end - process;
  RETURN_IF_ERROR(writer.status);
  std::vector<absl::Duration> took;
  absl::Duration cpu;
  for (const Asked &each : readers) {
    RETURN_IF_ERROR(each.status);
    took.insert(took.end(), each.took.begin(), each.took.end());
    cpu += each.cpu;
  }
  auto calls = static_cast<int64_t>(std::max<size_t>(took.size(), 1));
  return Result{.readers = TimesOf(std::move(took), scene.length),
                .writer = TimesOf(std::move(writer.took), scene.length),
                .program_cpu = cpu / calls,
                .server_cpu = (process - cpu - writer.cpu) / calls};
}

// The report.

struct Setting {
  std::string name;
  Scene scene;
};

// What is measured while `cpus` serve. With `bursts` also many programs at
// once.
std::vector<Setting> SettingsOf(const Options &options,
                                std::span<const int> cpus, int writer_cpu,
                                bool bursts) {
  std::vector<Setting> settings;
  for (std::optional<int> writer : {std::optional<int>(), {writer_cpu}}) {
    for (Kind kind : kKinds) {
      settings.push_back(
          {.name = absl::StrCat(NameOf(kind), writer ? "+writer" : ""),
           .scene = {.kind = kind,
                     .asking = {cpus.begin(), cpus.end()},
                     .programs = cpus.size(),
                     .writer = writer,
                     .length = options.length}});
    }
  }
  if (!bursts) return settings;
  // chosen: as many at each CPU as there are threads that could take its
  // requests, if all ask on each of 4.
  constexpr size_t kBurst = 32;
  for (size_t busy = 1; busy <= cpus.size(); busy *= 2) {
    std::span<const int> asking = cpus.first(busy);
    settings.push_back({.name = absl::StrCat("lookup,", kBurst, "on", busy),
                        .scene = {.kind = Kind::kLookup,
                                  .asking = {asking.begin(), asking.end()},
                                  .programs = kBurst,
                                  .length = options.length}});
  }
  return settings;
}

// The middle one of what `of` gives for each round.
template <typename Of>
auto Middle(std::span<const Result> rounds, Of of) {
  std::vector<std::invoke_result_t<Of, const Result &>> values;
  for (const Result &round : rounds) values.push_back(of(round));
  std::ranges::sort(values);
  return values[values.size() / 2];
}

void PrintHead() {
  absl::PrintF(
      "%4s %-16s %-10s %9s %9s %9s %8s %8s %8s %9s %7s %7s %8s %9s %9s %9s\n",
      "cpus", "asks", "store", "a_second", "worst", "best", "p50_us", "p99_us",
      "p99.9_us", "longest", "ask_us", "serve_us", "writes_s", "p50_us",
      "p99_us", "longest");
}

// Waits are the middle round's, and the longest of all rounds.
void Print(size_t cpus, const Setting &setting, std::string_view store,
           std::span<const Result> rounds) {
  auto us = [](absl::Duration time) {
    return absl::ToDoubleMicroseconds(time);
  };
  auto rate = [](const Result &round) { return round.readers.a_second; };
  absl::PrintF(
      "%4d %-16s %-10s %9.0f %9.0f %9.0f %8.1f %8.1f %8.1f %9.1f %7.2f %7.2f",
      cpus, setting.name, store, Middle(rounds, rate),
      rate(*std::ranges::min_element(rounds, {}, rate)),
      rate(*std::ranges::max_element(rounds, {}, rate)),
      us(Middle(rounds, [](const Result &r) { return r.readers.median; })),
      us(Middle(rounds, [](const Result &r) { return r.readers.p99; })),
      us(Middle(rounds, [](const Result &r) { return r.readers.p999; })),
      us(std::ranges::max(rounds, {},
                          [](const Result &r) { return r.readers.longest; })
             .readers.longest),
      us(Middle(rounds, [](const Result &r) { return r.program_cpu; })),
      us(Middle(rounds, [](const Result &r) { return r.server_cpu; })));
  if (setting.scene.writer.has_value()) {
    absl::PrintF(
        " %8.0f %9.1f %9.1f %9.1f",
        Middle(rounds, [](const Result &r) { return r.writer.a_second; }),
        us(Middle(rounds, [](const Result &r) { return r.writer.median; })),
        us(Middle(rounds, [](const Result &r) { return r.writer.p99; })),
        us(std::ranges::max(rounds, {}, [](const Result &r) {
             return r.writer.longest;
           }).writer.longest));
  }
  absl::PrintF("\n");
}

// Measures with `cpus` serving, and prints it.
absl::Status MeasureOn(const std::vector<NamedStore> &stores,
                       const Options &options, std::span<const int> cpus,
                       const std::vector<Setting> &settings, NewNames &names) {
  // By setting, then by store.
  std::vector<std::vector<std::vector<Result>>> results(
      settings.size(), std::vector<std::vector<Result>>(stores.size()));
  for (size_t round = 0; round < options.rounds; ++round) {
    for (size_t i = 0; i < stores.size(); ++i) {
      ASSIGN_OR_RETURN(absl_nonnull std::unique_ptr<Mounted> mounted,
                       Mounted::Start(stores[i].store, options.mountpoint, cpus,
                                      options.threads_of_cpu));
      for (size_t j = 0; j < settings.size(); ++j) {
        ASSIGN_OR_RETURN(Result result, Run(options, settings[j].scene, names));
        results[j][i].push_back(result);
      }
    }
  }
  for (size_t j = 0; j < settings.size(); ++j) {
    for (size_t i = 0; i < stores.size(); ++i) {
      Print(cpus.size(), settings[j], stores[i].name, results[j][i]);
    }
  }
  return absl::OkStatus();
}

// A program has a descriptor for each file that it asks for.
absl::Status AllowManyFiles() {
  ASSIGN_OR_RETURN(struct rlimit limit, syscalls::getrlimit(RLIMIT_NOFILE));
  // chosen: more than all programs of a burst have.
  constexpr rlim_t kFiles = 65536;
  limit.rlim_cur = std::max(limit.rlim_cur, kFiles);
  limit.rlim_max = std::max(limit.rlim_max, kFiles);
  return syscalls::setrlimit(RLIMIT_NOFILE, limit);
}

}  // namespace

Store::Reader::~Reader() = default;
Store::~Store() = default;

std::vector<TreeNode> NodesOf(const Tree &tree) {
  std::vector<TreeNode> nodes = {{.node = kRoot, .mode = kDirectoryMode}};
  auto add_directory = [&](uint64_t node, std::string name) {
    nodes.push_back({.node = node,
                     .parent = kRoot,
                     .name = std::move(name),
                     .mode = kDirectoryMode});
  };
  auto fill = [&](uint64_t directory, std::string_view prefix, size_t count,
                  mode_t mode) {
    for (size_t i = 0; i < count; ++i) {
      nodes.push_back(
          {.node = NodeIn(directory, prefix, i),
           .parent = directory,
           .name = absl::StrCat(prefix, i),
           .mode = mode,
           .target = S_ISLNK(mode) ? absl::StrCat("target", i) : ""});
    }
  };
  uint64_t next = kRoot + 1;
  for (size_t program = 0; program < tree.programs; ++program) {
    uint64_t own = next++;
    add_directory(own, absl::StrCat("own", program));
    fill(own, "file", tree.files, kFileMode);
    fill(own, "link", tree.links, kLinkMode);
    uint64_t list = next++;
    add_directory(list, absl::StrCat("list", program));
    fill(list, "file", tree.listed, kFileMode);
  }
  add_directory(next, std::string(kMade));
  return nodes;
}

absl_nonnull std::unique_ptr<Store> MakeEmptyStore(const Tree &tree) {
  return std::make_unique<EmptyStore>(tree);
}

absl::Status Measure(const std::vector<NamedStore> &stores,
                     const Options &options) {
  RETURN_IF_ERROR(AllowManyFiles());
  ASSIGN_OR_RETURN(std::vector<int> here, CpusHere());
  size_t most = std::ranges::max(options.cpus);
  if (std::max(most, options.writer_cpu + 1) > here.size()) {
    return bedrock::InvalidArgumentErrorBuilder()
           << "there are " << here.size() << " CPUs";
  }
  NewNames names;
  PrintHead();
  for (size_t count : options.cpus) {
    std::span<const int> cpus = std::span(here).first(count);
    RETURN_IF_ERROR(
        MeasureOn(stores, options, cpus,
                  SettingsOf(options, cpus, here[options.writer_cpu],
                             options.bursts && count == most),
                  names));
  }
  return absl::OkStatus();
}

}  // namespace parallel_bench
