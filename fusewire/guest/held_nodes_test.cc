// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The nodes and open files that a FileSystemServer keeps, against what each
// kernel counts: it is the kernel that forgets and releases them here. The
// locks too that it has the file system keep.
#include <fcntl.h>
#include <linux/fuse.h>
#include <linux/stat.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "bedrock/thread.h"
#include "fusewire/connection.h"
#include "fusewire/file_system.h"
#include "fusewire/file_system_server.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/guest/ring_mount.h"
#include "fusewire/init_choice.h"
#include "fusewire/kernel_ring.h"
#include "fusewire/node_ref.h"
#include "fusewire/ring_threads.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "test/qemu/guest/exported_handle.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::ElementsAre;
using ::testing::Eq;

// How many objects of a kind there are.
class Count {
 public:
  void Add(int change) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    count_ += change;
  }
  int Now() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return count_;
  }
  void WaitUntilNone() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    auto none = [this]()
                    ABSL_SHARED_LOCKS_REQUIRED(mutex_) { return count_ == 0; };
    mutex_.Await(absl::Condition(&none));
  }

 private:
  absl::Mutex mutex_;
  int count_ ABSL_GUARDED_BY(mutex_) = 0;
};

// One of them, for as long as it lives.
class Counted {
 public:
  explicit Counted(Count &count) : count_(count) { count_.Add(1); }
  Counted(const Counted &) = delete;
  Counted &operator=(const Counted &) = delete;
  Counted(Counted &&) = delete;
  Counted &operator=(Counted &&) = delete;
  ~Counted() { count_.Add(-1); }

 private:
  Count &count_;
};

struct CountedNode final {
  CountedNode(uint64_t number, Count &nodes) : id(number), counted(nodes) {}
  const uint64_t id;
  const Counted counted;
};
struct CountedFile final {
  explicit CountedFile(Count &files) : counted(files) {}
  const Counted counted;
};

using CountedEntry = Entry<CountedNode>;
using CountedOpened = Opened<CountedFile>;
using CountedCreated = Created<CountedNode, CountedFile>;

// A name in the root whose attributes no kernel takes.
constexpr std::string_view kBadName = "bad";

// When each file here was made.
constexpr absl::Time kBirth = absl::FromUnixNanos(1'700'000'000'000'000'001);

// One directory of empty files, of which the kernel may keep nothing.
class OneDirectory final {
 public:
  using Node = CountedNode;
  using OpenFile = CountedFile;

  // Of the nodes and open files that the kernel holds, without the root.
  Count nodes;
  Count files;

  // Puts a name into the directory that no request made.
  void Put(std::string_view name, mode_t type)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    New(name, type);
  }

  co::Co<absl::StatusOr<CountedEntry>> Lookup(
      const Header &, Node &, const dcfs::LookupRequest &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    co_return Find(request.name);
  }
  co::Co<absl::StatusOr<CountedEntry>> LookupId(const Header &, uint64_t id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    co_return FindId(id);
  }
  co::Co<absl::StatusOr<CountedEntry>> Mknod(const Header &, Node &,
                                             const dcfs::MknodRequest &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    co_return New(request.name, request.mode & S_IFMT);
  }
  co::Co<absl::StatusOr<CountedEntry>> Mkdir(const Header &, Node &,
                                             const dcfs::MkdirRequest &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    co_return New(request.name, S_IFDIR);
  }
  co::Co<absl::StatusOr<CountedEntry>> Symlink(
      const Header &, Node &, const dcfs::SymlinkRequest &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    co_return New(request.name, S_IFLNK);
  }
  co::Co<absl::StatusOr<CountedEntry>> Link(const Header &, Node &node, Node &,
                                            const dcfs::LinkRequest &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    uint64_t id = node.id;
    AddName(request.newname, id);
    co_return FindId(id);
  }
  co::Co<absl::StatusOr<AttrReply>> Getattr(const Header &header, Node &,
                                            OpenFile *absl_nullable,
                                            const dcfs::GetattrRequest &)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    co_return AttrReply{.attr = Attributes(header.nodeid), .timeout = {}};
  }
  co::Co<absl::StatusOr<StatxReply>> Statx(const Header &header, Node &,
                                           OpenFile *absl_nullable,
                                           const dcfs::StatxRequest &)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    co_return StatxReply{
        .attr = Attributes(header.nodeid), .birth_time = kBirth, .timeout = {}};
  }
  co::Co<absl::StatusOr<CountedOpened>> Open(const Header &, Node &,
                                             const dcfs::OpenRequest &) {
    co_return NewFile();
  }
  co::Co<absl::StatusOr<CountedOpened>> Opendir(const Header &, Node &,
                                                const dcfs::OpendirRequest &) {
    co_return NewFile();
  }
  co::Co<absl::StatusOr<CountedCreated>> Create(
      const Header &, Node &, const dcfs::CreateRequest &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    co_return CountedCreated{.entry = New(request.name, S_IFREG),
                             .open = NewFile()};
  }
  co::Co<absl::StatusOr<CountedCreated>> Tmpfile(const Header &, Node &,
                                                 const dcfs::TmpfileRequest &)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    co_return CountedCreated{.entry = New("", S_IFREG), .open = NewFile()};
  }
  co::Generator<DirEntryPlus<CountedNode>> Readdirplus(
      const Header &, OpenFile &, const dcfs::ReaddirplusRequest &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    std::vector<std::pair<std::string, uint64_t>> names = Names();
    for (uint64_t i = request.offset; i < names.size(); ++i) {
      const auto &[name, id] = names[i];
      absl::StatusOr<CountedEntry> entry = FindId(id);
      if (!entry.ok()) co_return entry.status();
      if (name == kBadName) entry->attr.st_mode = 0;
      co_yield DirEntryPlus<CountedNode>{
          .name = name, .entry = *std::move(entry), .next_offset = i + 1};
    }
    co_return absl::OkStatus();
  }
  // Keeps one lock at a time, of any file and range.
  co::Co<absl::StatusOr<std::optional<dcfs::FileLock>>> Getlk(
      const Header &, OpenFile &, const dcfs::GetlkRequest &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    co_return LockAgainst(request.owner);
  }
  co::Co<absl::Status> Setlk(const Header &, OpenFile &,
                             const dcfs::SetlkRequest &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    if (request.lock.type == F_UNLCK) {
      Unlock(request.owner);
      co_return absl::OkStatus();
    }
    while (HeldEvent unlocked = TryLock(request)) {
      if (!request.wait) co_return bedrock::ErrnoToStatus(EAGAIN, "locked");
      absl::Status waited = co_await unlocked->Wait();
      if (!waited.ok()) co_return waited;
    }
    co_return absl::OkStatus();
  }
  void WaitUntilALockIsWaitedFor() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    mutex_.Await(absl::Condition(&lock_waited_for_));
  }

 private:
  // The event that one lock ends. Owned by the lock and by each request that
  // waits for its end: such a request may still wait when the next lock is
  // taken, and no one of them is always the last.
  using HeldEvent = std::shared_ptr<co::Event>;

  std::optional<dcfs::FileLock> LockAgainst(uint64_t owner)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    if (!locked_ || lock_owner_ == owner) return std::nullopt;
    return lock_;
  }
  // Takes the lock, or gives what happens when the one in its way ends.
  absl_nullable HeldEvent TryLock(const dcfs::SetlkRequest &request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    if (locked_ && lock_owner_ != request.owner) {
      lock_waited_for_ = request.wait;
      return unlocked_;
    }
    // Owned as HeldEvent says.
    if (!locked_) unlocked_ = std::make_shared<co::Event>();
    locked_ = true;
    lock_ = request.lock;
    lock_owner_ = request.owner;
    return nullptr;
  }
  void Unlock(uint64_t owner) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    if (!locked_ || lock_owner_ != owner) return;
    locked_ = false;
    unlocked_->Set();
  }
  // The attributes of the root and of what New made.
  struct stat Attributes(uint64_t id) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    struct stat attr = {};
    attr.st_ino = id;
    attr.st_nlink = 1;
    attr.st_mode = (id == FUSE_ROOT_ID ? S_IFDIR : types_.at(id)) | S_IRWXU;
    return attr;
  }
  absl::StatusOr<CountedEntry> FindId(uint64_t id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    return CountedEntry{.id = id,
                        .node = MakeNode<CountedNode>(id, nodes),
                        .generation = 0,
                        .attr = Attributes(id),
                        .entry_timeout = {},
                        .attr_timeout = {}};
  }
  absl::StatusOr<CountedEntry> Find(std::string_view name)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    uint64_t id = 0;
    {
      absl::MutexLock lock(mutex_);
      auto found = names_.find(name);
      if (found == names_.end()) return bedrock::ErrnoToStatus(ENOENT, name);
      id = found->second;
    }
    return FindId(id);
  }
  void AddName(std::string_view name, uint64_t id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    names_.emplace(name, id);
  }
  // A new file with that name, or with none if it is empty.
  CountedEntry New(std::string_view name, mode_t type)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    uint64_t id = 0;
    {
      absl::MutexLock lock(mutex_);
      id = ++last_id_;
      types_.emplace(id, type);
      if (!name.empty()) names_.emplace(name, id);
    }
    return *FindId(id);
  }
  CountedOpened NewFile() {
    return {.file = std::make_unique<CountedFile>(files)};
  }
  std::vector<std::pair<std::string, uint64_t>> Names()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    return {names_.begin(), names_.end()};
  }

  absl::Mutex mutex_;
  uint64_t last_id_ ABSL_GUARDED_BY(mutex_) = FUSE_ROOT_ID;
  absl::flat_hash_map<uint64_t, mode_t> types_ ABSL_GUARDED_BY(mutex_);
  absl::btree_map<std::string, uint64_t> names_ ABSL_GUARDED_BY(mutex_);
  bool locked_ ABSL_GUARDED_BY(mutex_) = false;
  dcfs::FileLock lock_ ABSL_GUARDED_BY(mutex_);
  uint64_t lock_owner_ ABSL_GUARDED_BY(mutex_) = 0;
  absl_nullable HeldEvent unlocked_ ABSL_GUARDED_BY(mutex_);
  bool lock_waited_for_ ABSL_GUARDED_BY(mutex_) = false;
};

// Every read of a directory then asks for nodes too, and the kernel keeps no
// lock.
absl::StatusOr<dcfs::InitChoice> GrantReaddirplusExportAndLocks(
    const dcfs::InitOffer &offer) {
  dcfs::InitGrants grants(offer);
  grants.Grant(dcfs::InitFlag::kDoReaddirplus);
  grants.Grant(dcfs::InitFlag::kExportSupport);
  grants.Grant(dcfs::InitFlag::kPosixLocks);
  return dcfs::InitChoice{.grants = grants, .limits = {}};
}

// Has the kernel drop the names and inodes that nothing uses (proc_sys_vm(5)).
absl::Status DropCaches() {
  return bedrock::WriteStringToFile("/proc/sys/vm/drop_caches", "2");
}

class HeldNodesTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(device_, OpenDevice());
    ASSERT_THAT(bedrock::WriteStringToFile(kKernelRingSwitch, "1"), IsOk());
    ASSERT_THAT(RequireKernelRing(), IsOk());
    ASSERT_OK_AND_ASSIGN(mountpoint_, Mount(device_));
    ASSERT_OK_AND_ASSIGN(pool_, bedrock::BlockingPool::Create("blocking"));
    ASSERT_OK_AND_ASSIGN(stop_, bedrock::syscalls::eventfd(0));
    ASSERT_OK_AND_ASSIGN(std::vector<RingThread> plan, RingThreadsHere());
    ASSERT_OK_AND_ASSIGN(
        connection_,
        Connection::Start(device_, mountpoint_, &GrantReaddirplusExportAndLocks,
                          plan, server_, *pool_));
  }
  void TearDown() override {
    if (connection_ != nullptr) {
      EXPECT_THAT(bedrock::syscalls::eventfd_write(stop_, 1), IsOk());
      EXPECT_THAT(connection_->Serve(stop_), IsOk());
    }
    connection_.reset();
    if (!mountpoint_.empty()) {
      EXPECT_THAT(bedrock::BackingUmount2(mountpoint_, MNT_DETACH), IsOk());
    }
  }

  std::string Path(std::string_view name) const {
    return absl::StrCat(mountpoint_, "/", name);
  }
  // Asks for a node's attributes through a descriptor, which looks up no name.
  static int StatErrno(const bedrock::FileDescriptor &file) {
    return bedrock::StatusToErrno(bedrock::BackingFstat(file).status());
  }

  std::string mountpoint_;
  bedrock::FileDescriptor device_;
  bedrock::FileDescriptor stop_;
  OneDirectory files_;
  Count roots_;
  CountedNode root_{FUSE_ROOT_ID, roots_};
  FileSystemServer<OneDirectory> server_{files_, root_};
  absl_nullable std::unique_ptr<bedrock::BlockingPool> pool_;
  absl_nullable std::unique_ptr<Connection> connection_;
};

TEST_F(HeldNodesTest, EachNodeStaysUntilTheKernelForgetsIt) {
  constexpr mode_t kMode = S_IRWXU;
  bedrock::DirFd here = bedrock::DirFd::Cwd();
  ASSERT_THAT(bedrock::BackingMknodat(here, Path("node"), S_IFREG | kMode, 0),
              IsOk());
  ASSERT_THAT(bedrock::BackingMkdirat(here, Path("directory"), kMode), IsOk());
  ASSERT_THAT(bedrock::BackingSymlinkat("to", here, Path("symlink")), IsOk());
  ASSERT_THAT(bedrock::BackingLinkat(here, Path("node"), here, Path("link"), 0),
              IsOk());
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor created,
      bedrock::BackingOpenat(here, Path("created"), O_CREAT | O_RDWR, kMode));
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor unnamed,
      bedrock::BackingOpenat(here, mountpoint_, O_TMPFILE | O_RDWR, kMode));
  // The link is of a node that is there already.
  EXPECT_EQ(files_.nodes.Now(), 5);
  EXPECT_EQ(files_.files.Now(), 2);
  EXPECT_EQ(StatErrno(created), 0);
  EXPECT_EQ(StatErrno(unnamed), 0);

  // Lookups that nothing made, some of a node that the kernel has already.
  files_.Put("found", S_IFREG);
  // chosen: more than one, so that the kernel has them already.
  constexpr int kReads = 3;
  for (int i = 0; i < kReads; ++i) {
    EXPECT_THAT(bedrock::ListDirectory(mountpoint_),
                IsOkAndHolds(ElementsAre("created", "directory", "found",
                                         "link", "node", "symlink")));
  }
  ASSERT_THAT(bedrock::syscalls::stat(Path("found")), IsOk());

  // What a program has open stays.
  ASSERT_THAT(DropCaches(), IsOk());
  EXPECT_EQ(StatErrno(created), 0);
  EXPECT_EQ(StatErrno(unnamed), 0);
  EXPECT_THAT(created.Close(), IsOk());
  EXPECT_THAT(unnamed.Close(), IsOk());
  files_.files.WaitUntilNone();
  ASSERT_THAT(DropCaches(), IsOk());
  files_.nodes.WaitUntilNone();
}

TEST_F(HeldNodesTest, AnEntryThatTheKernelCannotUseIsForgotten) {
  files_.Put(kBadName, S_IFREG);
  // The kernel forgets it before it gives the program the list.
  EXPECT_THAT(bedrock::ListDirectory(mountpoint_),
              IsOkAndHolds(ElementsAre(kBadName)));
  EXPECT_EQ(files_.nodes.Now(), 0);
}

TEST_F(HeldNodesTest, AHandleOfAForgottenNodeOpensIt) {
  files_.Put("file", S_IFREG);
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor mount,
      bedrock::BackingOpenat(bedrock::DirFd::Cwd(), mountpoint_, O_RDONLY));
  ASSERT_OK_AND_ASSIGN(dcfs::ExportedHandle handle,
                       dcfs::ExportedHandle::Of(Path("file")));
  ASSERT_THAT(DropCaches(), IsOk());
  files_.nodes.WaitUntilNone();
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor file,
      bedrock::BackingOpenByHandleAt(mount, handle.get(), O_PATH));
  EXPECT_THAT(files_.nodes.Now(), Eq(1));
  EXPECT_EQ(StatErrno(file), 0);
}

TEST_F(HeldNodesTest, AProgramGetsTheTimeAFileWasMade) {
  files_.Put("file", S_IFREG);
  ASSERT_OK_AND_ASSIGN(
      struct statx found,
      bedrock::BackingStatx(bedrock::DirFd::Cwd(), Path("file"), 0,
                            STATX_BASIC_STATS | STATX_BTIME));
  EXPECT_NE(found.stx_mask & STATX_BTIME, 0u);
  EXPECT_EQ(absl::FromUnixSeconds(found.stx_btime.tv_sec) +
                absl::Nanoseconds(found.stx_btime.tv_nsec),
            kBirth);
  EXPECT_EQ(found.stx_mode, S_IFREG | S_IRWXU);
}

// No proof: tried //proofs, which has what a lock's request and answer say, but
// not when the kernel asks and what it tells the program. The locks are those
// of open files, so that one process has two owners.
TEST_F(HeldNodesTest, TheFileSystemKeepsTheLocksOfAFile) {
  files_.Put("file", S_IFREG);
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor first,
                       bedrock::syscalls::open(Path("file"), O_RDWR));
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor second,
                       bedrock::syscalls::open(Path("file"), O_RDWR));
  constexpr off_t kStart = 5;
  constexpr off_t kLength = 7;
  struct flock lock = {.l_type = F_WRLCK,
                       .l_whence = SEEK_SET,
                       .l_start = kStart,
                       .l_len = kLength,
                       .l_pid = 0};
  ASSERT_THAT(bedrock::syscalls::fcntl<F_OFD_SETLK>(first, lock), IsOk());
  EXPECT_EQ(bedrock::StatusToErrno(
                bedrock::syscalls::fcntl<F_OFD_SETLK>(second, lock)),
            EAGAIN);
  // As a process, which is told of another's.
  ASSERT_OK_AND_ASSIGN(struct flock held,
                       bedrock::syscalls::fcntl<F_GETLK>(second, lock));
  EXPECT_EQ(held.l_type, F_WRLCK);
  EXPECT_EQ(held.l_start, kStart);
  EXPECT_EQ(held.l_len, kLength);
  // The kernel, if it kept the lock itself, would say -1, and the wait below
  // would not end.
  ASSERT_EQ(held.l_pid, bedrock::syscalls::getpid());

  // One that waits gets it when the first ends.
  std::promise<absl::Status> taken;
  ASSERT_OK_AND_ASSIGN(
      bedrock::Thread program,
      bedrock::Thread::Start({.name = "program"}, [&second, &lock, &taken] {
        taken.set_value(bedrock::syscalls::fcntl<F_OFD_SETLKW>(second, lock));
      }));
  files_.WaitUntilALockIsWaitedFor();
  struct flock unlock = lock;
  unlock.l_type = F_UNLCK;
  EXPECT_THAT(bedrock::syscalls::fcntl<F_OFD_SETLK>(first, unlock), IsOk());
  EXPECT_THAT(taken.get_future().get(), IsOk());
  EXPECT_EQ(bedrock::StatusToErrno(
                bedrock::syscalls::fcntl<F_OFD_SETLK>(first, lock)),
            EAGAIN);
}

}  // namespace
}  // namespace fusewire
