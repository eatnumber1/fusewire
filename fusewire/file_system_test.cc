// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Each request of the kernel, through a slot, to the method that answers it and
// back as a reply.
#include "fusewire/file_system.h"

#include <asm-generic/errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <linux/limits.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/time/time.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/file_system_server.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/node_ref.h"
#include "fusewire/own_file.h"
#include "fusewire/put_whole.h"
#include "fusewire/replies.h"
#include "fusewire/testonly/fake_queue.h"
#include "fusewire/testonly/serving_slot.h"
#include "fusewire/transfer.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/status_macros.h"
#include "ringwork/turns.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::IsEmpty;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::SizeIs;
using ::testing::UnorderedElementsAre;

// chosen: distinct values, so that one in the wrong place shows.
constexpr uint64_t kNode = 5;
constexpr uint64_t kOther = 6;
constexpr uint64_t kGiven = 7;
constexpr uint64_t kUnique = 42;
constexpr uint32_t kCount = 17;
constexpr uint32_t kRoom = 512;
constexpr size_t kPayloadSize = 8192;
constexpr std::string_view kText = "text";
constexpr uint64_t kInode = 8;
// No node and no open file has it.
constexpr uint64_t kNone = std::numeric_limits<uint64_t>::max();

struct FakeNode {
  explicit FakeNode(uint64_t number) : id(number) {}
  const uint64_t id;
};
struct FakeFile {
  explicit FakeFile(int number) : id(number) {}
  const int id;
};

using FakeEntry = Entry<FakeNode>;
using FakeOpened = Opened<FakeFile>;
using FakeCreated = Created<FakeNode, FakeFile>;
using FakeDirEntryPlus = DirEntryPlus<FakeNode>;

// An entry whose node is null.
FakeEntry EntryOf(uint64_t id, mode_t type) {
  FakeEntry entry = {.id = id,
                     .generation = kNode + 2,
                     .entry_timeout = absl::Seconds(1),
                     .attr_timeout = absl::Seconds(2)};
  entry.attr.st_ino = kInode;
  entry.attr.st_mode = type;
  return entry;
}
dcfs::EntryReply Wire(const FakeEntry &entry) {
  return {.nodeid = entry.id,
          .generation = entry.generation,
          .attr = entry.attr,
          .entry_timeout = entry.entry_timeout,
          .attr_timeout = entry.attr_timeout};
}
AttrReply Attr() {
  AttrReply reply = {.timeout = absl::Seconds(kCount)};
  reply.attr.st_ino = kInode + 1;
  return reply;
}
StatxReply SomeStatx() {
  return {.attr = Attr().attr,
          .birth_time = absl::FromUnixSeconds(kCount),
          .timeout = absl::Seconds(kCount + 1)};
}
dcfs::FileLock Lock() {
  return {.start = 1, .end = kCount, .type = F_WRLCK, .pid = kRoom};
}
struct statvfs Stats() {
  struct statvfs stats = {};
  stats.f_bsize = kRoom;
  return stats;
}

// Writes down what is asked of it, and answers with the values above.
class FakeFileSystem final {
 public:
  using Node = FakeNode;
  using OpenFile = FakeFile;

  // The methods called, each with the nodes and open files that it got.
  std::vector<std::string> calls;
  // What each returns.
  absl::Status status;
  // What Read reads, and says that it read.
  std::string data;
  size_t read_size = 0;
  // What Readlink and Listxattr say that they gave, if not what they did.
  std::optional<size_t> value_size = std::nullopt;
  // The entries of a directory, and how many the reader took.
  std::vector<std::string> names;
  size_t taken = 0;

  co::Co<absl::Status> Unlink(const Header &, Node &node,
                              const dcfs::UnlinkRequest &) {
    co_return Called("Unlink", {Name(node)});
  }
  co::Co<absl::Status> Rmdir(const Header &, Node &node,
                             const dcfs::RmdirRequest &) {
    co_return Called("Rmdir", {Name(node)});
  }
  co::Co<absl::Status> Rename(const Header &, Node &from, Node &to,
                              const dcfs::RenameRequest &) {
    co_return Called("Rename", {Name(from), Name(to)});
  }
  co::Co<absl::Status> Access(const Header &, Node &node,
                              const dcfs::AccessRequest &) {
    co_return Called("Access", {Name(node)});
  }
  co::Co<absl::Status> Syncfs(const Header &, Node &node,
                              const dcfs::SyncfsRequest &) {
    co_return Called("Syncfs", {Name(node)});
  }
  co::Co<absl::StatusOr<std::optional<dcfs::FileLock>>> Getlk(
      const Header &, OpenFile &file, const dcfs::GetlkRequest &) {
    absl::Status called = Called("Getlk", {Name(&file)});
    if (!called.ok()) co_return called;
    co_return Lock();
  }
  co::Co<absl::Status> Setlk(const Header &, OpenFile &file,
                             const dcfs::SetlkRequest &request) {
    co_return Called(request.wait ? "Setlkw" : "Setlk", {Name(&file)});
  }
  co::Co<absl::StatusOr<uint32_t>> Poll(const Header &, OpenFile &file,
                                        const dcfs::PollRequest &) {
    absl::Status called = Called("Poll", {Name(&file)});
    if (!called.ok()) co_return called;
    co_return uint32_t{POLLIN};
  }
  co::Co<absl::Status> Setxattr(const Header &, Node &node,
                                const dcfs::SetxattrRequest &) {
    co_return Called("Setxattr", {Name(node)});
  }
  co::Co<absl::Status> Removexattr(const Header &, Node &node,
                                   const dcfs::RemovexattrRequest &) {
    co_return Called("Removexattr", {Name(node)});
  }
  co::Co<absl::Status> Fallocate(const Header &, OpenFile &file,
                                 const dcfs::FallocateRequest &) {
    co_return Called("Fallocate", {Name(&file)});
  }
  co::Co<absl::Status> Fsync(const Header &, OpenFile &file,
                             const dcfs::FsyncRequest &) {
    co_return Called("Fsync", {Name(&file)});
  }
  co::Co<absl::Status> Flush(const Header &, OpenFile &file,
                             const dcfs::FlushRequest &) {
    co_return Called("Flush", {Name(&file)});
  }
  co::Co<absl::Status> Release(const Header &,
                               absl_nonnull std::unique_ptr<OpenFile> file,
                               const dcfs::ReleaseRequest &) {
    co_return Called("Release", {Name(file.get())});
  }
  co::Co<absl::Status> Fsyncdir(const Header &, OpenFile &file,
                                const dcfs::FsyncdirRequest &) {
    co_return Called("Fsyncdir", {Name(&file)});
  }
  co::Co<absl::Status> Releasedir(const Header &,
                                  absl_nonnull std::unique_ptr<OpenFile> file,
                                  const dcfs::ReleasedirRequest &) {
    co_return Called("Releasedir", {Name(file.get())});
  }
  co::Co<absl::StatusOr<FakeEntry>> Lookup(const Header &, Node &node,
                                           const dcfs::LookupRequest &) {
    absl::Status called = Called("Lookup", {Name(node)});
    if (!called.ok()) co_return called;
    co_return Give(S_IFREG);
  }
  co::Co<absl::StatusOr<FakeEntry>> LookupId(const Header &, uint64_t id) {
    absl::Status called = Called("LookupId", {absl::StrCat("node ", id)});
    if (!called.ok()) co_return called;
    co_return Give(S_IFREG);
  }
  co::Co<absl::StatusOr<FakeEntry>> Mknod(const Header &, Node &node,
                                          const dcfs::MknodRequest &) {
    absl::Status called = Called("Mknod", {Name(node)});
    if (!called.ok()) co_return called;
    co_return Give(S_IFREG);
  }
  co::Co<absl::StatusOr<FakeEntry>> Mkdir(const Header &, Node &node,
                                          const dcfs::MkdirRequest &) {
    absl::Status called = Called("Mkdir", {Name(node)});
    if (!called.ok()) co_return called;
    co_return Give(S_IFDIR);
  }
  co::Co<absl::StatusOr<FakeEntry>> Symlink(const Header &, Node &node,
                                            const dcfs::SymlinkRequest &) {
    absl::Status called = Called("Symlink", {Name(node)});
    if (!called.ok()) co_return called;
    co_return Give(S_IFLNK);
  }
  co::Co<absl::StatusOr<FakeEntry>> Link(const Header &, Node &node,
                                         Node &parent,
                                         const dcfs::LinkRequest &) {
    absl::Status called = Called("Link", {Name(node), Name(parent)});
    if (!called.ok()) co_return called;
    co_return Give(S_IFREG);
  }
  co::Co<absl::StatusOr<AttrReply>> Getattr(const Header &, Node &node,
                                            OpenFile *absl_nullable file,
                                            const dcfs::GetattrRequest &) {
    absl::Status called = Called("Getattr", {Name(node), Name(file)});
    if (!called.ok()) co_return called;
    co_return Attr();
  }
  co::Co<absl::StatusOr<StatxReply>> Statx(const Header &, Node &node,
                                           OpenFile *absl_nullable file,
                                           const dcfs::StatxRequest &) {
    absl::Status called = Called("Statx", {Name(node), Name(file)});
    if (!called.ok()) co_return called;
    co_return SomeStatx();
  }
  co::Co<absl::StatusOr<AttrReply>> Setattr(const Header &, Node &node,
                                            OpenFile *absl_nullable file,
                                            const dcfs::SetattrRequest &) {
    absl::Status called = Called("Setattr", {Name(node), Name(file)});
    if (!called.ok()) co_return called;
    co_return Attr();
  }
  co::Co<absl::StatusOr<size_t>> Readlink(const Header &, Node &node,
                                          const dcfs::ReadlinkRequest &,
                                          std::span<char> out) {
    absl::Status called = Called("Readlink", {Name(node)});
    if (!called.ok()) co_return called;
    if (value_size.has_value()) co_return *value_size;
    co_return PutWhole(kText, out);
  }
  co::Co<absl::StatusOr<struct statvfs>> Statfs(const Header &, Node &node,
                                                const dcfs::StatfsRequest &) {
    absl::Status called = Called("Statfs", {Name(node)});
    if (!called.ok()) co_return called;
    co_return Stats();
  }
  co::Co<absl::StatusOr<size_t>> Getxattr(const Header &, Node &node,
                                          const dcfs::GetxattrRequest &request,
                                          std::span<char> out) {
    absl::StatusOr<size_t> size = PutWhole(kText, out);
    absl::Status called =
        Called("Getxattr", {Name(node), std::string(request.name)});
    if (!called.ok()) co_return called;
    co_return size;
  }
  co::Co<absl::StatusOr<size_t>> Listxattr(const Header &, Node &node,
                                           const dcfs::ListxattrRequest &,
                                           std::span<char> out) {
    absl::Status called = Called("Listxattr", {Name(node)});
    if (!called.ok()) co_return called;
    if (value_size.has_value()) co_return *value_size;
    co_return PutWhole(kText, out);
  }
  co::Co<absl::StatusOr<FakeOpened>> Open(const Header &, Node &node,
                                          const dcfs::OpenRequest &) {
    absl::Status called = Called("Open", {Name(node)});
    if (!called.ok()) co_return called;
    co_return GiveOpen();
  }
  co::Co<absl::StatusOr<FakeOpened>> Opendir(const Header &, Node &node,
                                             const dcfs::OpendirRequest &) {
    absl::Status called = Called("Opendir", {Name(node)});
    if (!called.ok()) co_return called;
    co_return GiveOpen();
  }
  co::Co<absl::StatusOr<FakeCreated>> Create(const Header &, Node &node,
                                             const dcfs::CreateRequest &) {
    absl::Status called = Called("Create", {Name(node)});
    if (!called.ok()) co_return called;
    co_return FakeCreated{.entry = Give(S_IFREG), .open = GiveOpen()};
  }
  co::Co<absl::StatusOr<FakeCreated>> Tmpfile(const Header &, Node &node,
                                              const dcfs::TmpfileRequest &) {
    absl::Status called = Called("Tmpfile", {Name(node)});
    if (!called.ok()) co_return called;
    co_return FakeCreated{.entry = Give(S_IFREG), .open = GiveOpen()};
  }
  co::Co<absl::StatusOr<uint32_t>> Write(const Header &, OpenFile &file,
                                         const dcfs::WriteRequest &) {
    absl::Status called = Called("Write", {Name(&file)});
    if (!called.ok()) co_return called;
    co_return uint32_t{kCount};
  }
  co::Co<absl::StatusOr<uint64_t>> CopyFileRange(
      const Header &, OpenFile &from, OpenFile &to,
      const dcfs::CopyFileRangeRequest &) {
    absl::Status called = Called("CopyFileRange", {Name(&from), Name(&to)});
    if (!called.ok()) co_return called;
    co_return uint64_t{kCount};
  }
  co::Co<absl::StatusOr<int64_t>> Lseek(const Header &, OpenFile &file,
                                        const dcfs::LseekRequest &) {
    absl::Status called = Called("Lseek", {Name(&file)});
    if (!called.ok()) co_return called;
    co_return int64_t{kCount};
  }
  co::Co<absl::StatusOr<IoctlReply>> Ioctl(const Header &, OpenFile &file,
                                           const dcfs::FuseIoctlRequest &) {
    absl::Status called = Called("Ioctl", {Name(&file)});
    if (!called.ok()) co_return called;
    co_return IoctlReply{.result = -EAGAIN, .out = std::string(kText)};
  }

  co::Co<absl::StatusOr<size_t>> Read(const Header &, OpenFile &file,
                                      const dcfs::ReadRequest &,
                                      std::span<char> out) {
    absl::Status called = Called("Read", {Name(&file)});
    if (!called.ok()) co_return called;
    std::ranges::copy(data, out.begin());
    co_return read_size;
  }
  co::Generator<DirEntry> Readdir(const Header &, OpenFile &file,
                                  const dcfs::ReaddirRequest &) {
    absl::Status called = Called("Readdir", {Name(&file)});
    for (const std::string &name : names) {
      co_yield DirEntry{.name = name,
                        .ino = kInode,
                        .mode = S_IFREG,
                        .next_offset = taken + 1};
      ++taken;
    }
    co_return called;
  }
  co::Generator<FakeDirEntryPlus> Readdirplus(
      const Header &, OpenFile &file, const dcfs::ReaddirplusRequest &) {
    absl::Status called = Called("Readdirplus", {Name(&file)});
    for (const std::string &name : names) {
      co_yield FakeDirEntryPlus{
          .name = name, .entry = Give(S_IFREG), .next_offset = taken + 1};
      ++taken;
    }
    co_return called;
  }

  co::Co<absl::Status> Forgotten(std::span<const NodeRef<Node>> gone) {
    std::vector<std::string> about;
    about.reserve(gone.size());
    for (const NodeRef<Node> &node : gone) about.push_back(Name(*node));
    absl::Status called = Called("Forgotten", about);
    if (go_on == nullptr) co_return called;
    co_return co_await go_on->Wait();
  }
  // What Forgotten waits for, unless null.
  co::Event *absl_nullable go_on = nullptr;
  static bool ForgetsFirst(const Header &header) {
    return header.opcode == FUSE_GETATTR && header.nodeid == kOther;
  }

  // What the methods that give a node or an open file give: a new object each
  // time, of this number and, if it is not 0, this type.
  uint64_t gives = kGiven;
  mode_t gives_type = 0;
  // Whether they leave the object out.
  bool gives_null = false;
  // The backing file of an open file.
  std::optional<int32_t> backing_id = kCount;
  // Those that they gave.
  std::vector<std::weak_ptr<Node>> nodes;
  int files = 0;

 private:
  FakeEntry Give(mode_t type) {
    FakeEntry entry = EntryOf(gives, gives_type == 0 ? type : gives_type);
    if (gives_null) return entry;
    entry.node = MakeNode<FakeNode>(gives);
    nodes.push_back(entry.node);
    return entry;
  }
  FakeOpened GiveOpen() {
    FakeOpened open = {.backing_id = backing_id,
                       .no_flush = true,
                       .direct_io = true,
                       .parallel_direct_writes = true,
                       .keep_listing = true};
    if (!gives_null) open.file = std::make_unique<FakeFile>(++files);
    return open;
  }
  static std::string Name(const Node &node) {
    return absl::StrCat("node ", node.id);
  }
  static std::string Name(const OpenFile *absl_nullable file) {
    if (file == nullptr) return "no file";
    return absl::StrCat("file ", file->id);
  }
  absl::Status Called(std::string_view method,
                      const std::vector<std::string> &about) {
    calls.push_back(absl::StrCat(method, " ", absl::StrJoin(about, " ")));
    return status;
  }
};
template <typename T>
std::string Raw(const T &value) {
  auto bytes = std::bit_cast<std::array<char, sizeof(T)>>(value);
  return {bytes.begin(), bytes.end()};
}
std::string Text(std::span<const char> bytes) {
  return {bytes.begin(), bytes.end()};
}
// A name in a request, which ends with a NUL.
std::string Name(std::string_view name) { return std::string(name) + '\0'; }

std::string EntryBytes(mode_t type) {
  return Text(dcfs::EncodeEntry(Wire(EntryOf(kGiven, type))));
}
std::string AttrBytes() {
  return Text(dcfs::EncodeAttr(Attr().attr, Attr().timeout));
}
std::string StatxBytes() {
  StatxReply reply = SomeStatx();
  return Text(dcfs::EncodeStatx(reply.attr, reply.birth_time, reply.timeout));
}
dcfs::OpenReply OpenOf(uint64_t handle) {
  return {.fh = handle,
          .backing_id = kCount,
          .no_flush = true,
          .direct_io = true,
          .parallel_direct_writes = true,
          .keep_listing = true};
}
std::string OpenBytes(uint64_t handle) {
  return Text(dcfs::EncodeOpen(OpenOf(handle)));
}
// The header of a request about the open file `handle`.
template <typename T>
std::string AboutFile(uint64_t handle, T in = {}) {
  in.fh = handle;
  return Raw(in);
}
std::string MknodHeader() {
  fuse_mknod_in in = {};
  in.mode = S_IFREG;
  return Raw(in);
}
std::string GetattrHeader(uint64_t handle) {
  fuse_getattr_in in = {};
  in.getattr_flags = FUSE_GETATTR_FH;
  return AboutFile(handle, in);
}
std::string StatxHeader(uint64_t handle) {
  fuse_statx_in in = {};
  in.getattr_flags = FUSE_GETATTR_FH;
  return AboutFile(handle, in);
}
std::string SetattrHeader(uint64_t handle) {
  fuse_setattr_in in = {};
  in.valid = FATTR_FH;
  return AboutFile(handle, in);
}
std::string LinkHeader(uint64_t node) {
  fuse_link_in in = {};
  in.oldnodeid = node;
  return Raw(in);
}
std::string RenameHeader(uint64_t directory) {
  fuse_rename2_in in = {};
  in.newdir = directory;
  return Raw(in);
}
std::string CopyHeader(uint64_t from, uint64_t to) {
  fuse_copy_file_range_in in = {};
  in.fh_in = from;
  in.fh_out = to;
  return Raw(in);
}
std::string ForgetHeader(uint64_t lookups) {
  fuse_forget_in in = {};
  in.nlookup = lookups;
  return Raw(in);
}
// Only the first 8 bytes of the struct come (FUSE_COMPAT_SETXATTR_IN_SIZE).
std::string SetxattrHeader() {
  fuse_setxattr_in in = {};
  in.size = 1;
  return Raw(in).substr(0, FUSE_COMPAT_SETXATTR_IN_SIZE);
}
std::string GetxattrHeader(size_t size) {
  fuse_getxattr_in in = {};
  in.size = static_cast<uint32_t>(size);
  return Raw(in);
}
std::string ReadHeader(uint64_t file, size_t size) {
  fuse_read_in in = {};
  in.fh = file;
  in.size = static_cast<uint32_t>(size);
  return Raw(in);
}
std::string WriteHeader(uint64_t file, size_t size) {
  fuse_write_in in = {};
  in.fh = file;
  in.size = static_cast<uint32_t>(size);
  return Raw(in);
}
std::string IoctlHeader(uint64_t file, size_t out_size) {
  fuse_ioctl_in in = {};
  in.fh = file;
  in.out_size = static_cast<uint32_t>(out_size);
  return Raw(in);
}

int ErrnoOf(const absl::StatusOr<size_t> &answer) {
  return bedrock::StatusToErrno(answer.status());
}

// The number that the reply to an open gives, at its end.
uint64_t OpenedNumber(std::string_view reply) {
  std::array<char, sizeof(fuse_open_out)> opened = {};
  EXPECT_THAT(reply.size(), Ge(opened.size()));
  if (reply.size() < opened.size()) return kNone;
  std::ranges::copy(reply.substr(reply.size() - opened.size()), opened.begin());
  return std::bit_cast<fuse_open_out>(opened).fh;
}

class FileSystemTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Any file: nothing reads it.
    std::string path = ::testing::TempDir() + "/device.XXXXXX";
    ASSERT_OK_AND_ASSIGN(device_, bedrock::syscalls::mkstemp(path));
    serving_.Start();
    // Nodes and open files that a request can be about.
    for (uint64_t node : {kNode, kOther}) {
      files_.gives = node;
      Send(FUSE_LOOKUP, "", Name("n"), FUSE_ROOT_ID);
    }
    files_.gives = kGiven;
    for (uint64_t *file : {&first_file_, &second_file_}) {
      Send(FUSE_OPEN, Raw(fuse_open_in{}), "");
      *file = OpenedNumber(queue_.reply());
    }
    files_.calls.clear();
    files_.nodes.clear();
  }

  // Sends a request, whose reply is then in queue_.
  void Send(uint32_t opcode, std::string_view op_header,
            std::string_view payload, uint64_t node = kNode) {
    queue_.Send(opcode, kUnique, op_header, payload, node);
  }
  int Error() const { return -queue_.reply_header().error; }
  // The kernel's forget, which comes through the device.
  void Forget(uint64_t node, uint64_t lookups) {
    std::vector<dcfs::ForgetOne> forgets = {
        {.nodeid = node, .nlookup = lookups}};
    EXPECT_THAT(Forget(forgets), Optional(IsOk()));
  }
  std::optional<absl::Status> Forget(std::span<const dcfs::ForgetOne> forgets) {
    co::Request<absl::Status> request(queue_, server_.Forget(forgets));
    request.Start();
    return request.result();
  }
  // The errno of a request about the node.
  int StatErrno(uint64_t node) {
    Send(FUSE_GETATTR, Raw(fuse_getattr_in{}), "", node);
    return Error();
  }

  bedrock::FileDescriptor device_;
  FakeQueue queue_;
  FakeFileSystem files_;
  FakeNode root_{FUSE_ROOT_ID};
  FileSystemServer<FakeFileSystem> server_{files_, root_};
  ServingSlot serving_{queue_, device_, 0, kPayloadSize, server_};
  // The open files that a test starts with, as the server numbers them.
  uint64_t first_file_ = kNone;
  uint64_t second_file_ = kNone;
};

TEST_F(FileSystemTest, EachRequestGetsTheReplyOfItsMethod) {
  struct Case {
    uint32_t opcode;
    std::string op_header;
    std::string payload;
    std::string call;
    std::string reply;
  };
  std::vector<Case> cases = {
      {.opcode = FUSE_LOOKUP,
       .op_header = "",
       .payload = Name("n"),
       .call = "Lookup node 5",
       .reply = EntryBytes(S_IFREG)},
      {.opcode = FUSE_MKNOD,
       .op_header = MknodHeader(),
       .payload = Name("n"),
       .call = "Mknod node 5",
       .reply = EntryBytes(S_IFREG)},
      {.opcode = FUSE_MKDIR,
       .op_header = Raw(fuse_mkdir_in{}),
       .payload = Name("n"),
       .call = "Mkdir node 5",
       .reply = EntryBytes(S_IFDIR)},
      {.opcode = FUSE_SYMLINK,
       .op_header = "",
       .payload = Name("n") + Name("to"),
       .call = "Symlink node 5",
       .reply = EntryBytes(S_IFLNK)},
      {.opcode = FUSE_LINK,
       .op_header = LinkHeader(kOther),
       .payload = Name("n"),
       .call = "Link node 6 node 5",
       .reply = EntryBytes(S_IFREG)},
      {.opcode = FUSE_UNLINK,
       .op_header = "",
       .payload = Name("n"),
       .call = "Unlink node 5",
       .reply = ""},
      {.opcode = FUSE_RMDIR,
       .op_header = "",
       .payload = Name("n"),
       .call = "Rmdir node 5",
       .reply = ""},
      {.opcode = FUSE_RENAME2,
       .op_header = RenameHeader(kOther),
       .payload = Name("n") + Name("to"),
       .call = "Rename node 5 node 6",
       .reply = ""},
      {.opcode = FUSE_SYNCFS,
       .op_header = Raw(fuse_syncfs_in{}),
       .payload = "",
       .call = "Syncfs node 5",
       .reply = ""},
      {.opcode = FUSE_GETATTR,
       .op_header = Raw(fuse_getattr_in{}),
       .payload = "",
       .call = "Getattr node 5 no file",
       .reply = AttrBytes()},
      {.opcode = FUSE_STATX,
       .op_header = Raw(fuse_statx_in{}),
       .payload = "",
       .call = "Statx node 5 no file",
       .reply = StatxBytes()},
      {.opcode = FUSE_SETATTR,
       .op_header = Raw(fuse_setattr_in{}),
       .payload = "",
       .call = "Setattr node 5 no file",
       .reply = AttrBytes()},
      {.opcode = FUSE_READLINK,
       .op_header = "",
       .payload = "",
       .call = "Readlink node 5",
       .reply = std::string(kText)},
      {.opcode = FUSE_ACCESS,
       .op_header = Raw(fuse_access_in{}),
       .payload = "",
       .call = "Access node 5",
       .reply = ""},
      {.opcode = FUSE_STATFS,
       .op_header = "",
       .payload = "",
       .call = "Statfs node 5",
       .reply = Text(dcfs::EncodeStatfs(Stats()))},
      {.opcode = FUSE_GETXATTR,
       .op_header = GetxattrHeader(kRoom),
       .payload = Name("n"),
       .call = "Getxattr node 5 n",
       .reply = std::string(kText)},
      {.opcode = FUSE_LISTXATTR,
       .op_header = GetxattrHeader(kRoom),
       .payload = "",
       .call = "Listxattr node 5",
       .reply = std::string(kText)},
      {.opcode = FUSE_SETXATTR,
       .op_header = SetxattrHeader(),
       .payload = Name("n") + "v",
       .call = "Setxattr node 5",
       .reply = ""},
      {.opcode = FUSE_REMOVEXATTR,
       .op_header = "",
       .payload = Name("n"),
       .call = "Removexattr node 5",
       .reply = ""},
      {.opcode = FUSE_WRITE,
       .op_header = WriteHeader(first_file_, 1),
       .payload = "d",
       .call = "Write file 1",
       .reply = Text(dcfs::EncodeWritten(kCount))},
      {.opcode = FUSE_COPY_FILE_RANGE,
       .op_header = CopyHeader(first_file_, second_file_),
       .payload = "",
       .call = "CopyFileRange file 1 file 2",
       .reply = Text(dcfs::EncodeCopied(dcfs::CopyWidth::kNarrow, kCount))},
      {.opcode = FUSE_COPY_FILE_RANGE_64,
       .op_header = CopyHeader(first_file_, second_file_),
       .payload = "",
       .call = "CopyFileRange file 1 file 2",
       .reply = Text(dcfs::EncodeCopied(dcfs::CopyWidth::kWide, kCount))},
      {.opcode = FUSE_LSEEK,
       .op_header = AboutFile<fuse_lseek_in>(first_file_),
       .payload = "",
       .call = "Lseek file 1",
       .reply = Text(dcfs::EncodeLseek(kCount))},
      {.opcode = FUSE_IOCTL,
       .op_header = IoctlHeader(first_file_, kRoom),
       .payload = "",
       .call = "Ioctl file 1",
       .reply = dcfs::EncodeIoctl(-EAGAIN, kText)},
      {.opcode = FUSE_FALLOCATE,
       .op_header = AboutFile<fuse_fallocate_in>(first_file_),
       .payload = "",
       .call = "Fallocate file 1",
       .reply = ""},
      {.opcode = FUSE_FSYNC,
       .op_header = AboutFile<fuse_fsync_in>(first_file_),
       .payload = "",
       .call = "Fsync file 1",
       .reply = ""},
      {.opcode = FUSE_FLUSH,
       .op_header = AboutFile<fuse_flush_in>(first_file_),
       .payload = "",
       .call = "Flush file 1",
       .reply = ""},
      {.opcode = FUSE_GETLK,
       .op_header = AboutFile<fuse_lk_in>(first_file_),
       .payload = "",
       .call = "Getlk file 1",
       .reply = Text(dcfs::EncodeLock(Lock()))},
      {.opcode = FUSE_SETLK,
       .op_header = AboutFile<fuse_lk_in>(first_file_),
       .payload = "",
       .call = "Setlk file 1",
       .reply = ""},
      {.opcode = FUSE_SETLKW,
       .op_header = AboutFile<fuse_lk_in>(first_file_),
       .payload = "",
       .call = "Setlkw file 1",
       .reply = ""},
      {.opcode = FUSE_POLL,
       .op_header = AboutFile<fuse_poll_in>(first_file_),
       .payload = "",
       .call = "Poll file 1",
       .reply = Text(dcfs::EncodePoll(POLLIN))},
      {.opcode = FUSE_FSYNCDIR,
       .op_header = AboutFile<fuse_fsync_in>(first_file_),
       .payload = "",
       .call = "Fsyncdir file 1",
       .reply = ""},
      {.opcode = FUSE_GETATTR,
       .op_header = GetattrHeader(second_file_),
       .payload = "",
       .call = "Getattr node 5 file 2",
       .reply = AttrBytes()},
      {.opcode = FUSE_STATX,
       .op_header = StatxHeader(second_file_),
       .payload = "",
       .call = "Statx node 5 file 2",
       .reply = StatxBytes()},
      {.opcode = FUSE_SETATTR,
       .op_header = SetattrHeader(second_file_),
       .payload = "",
       .call = "Setattr node 5 file 2",
       .reply = AttrBytes()},
  };
  for (const Case &each : cases) {
    SCOPED_TRACE(each.call);
    files_.calls.clear();
    files_.status = absl::OkStatus();
    Send(each.opcode, each.op_header, each.payload);
    EXPECT_THAT(files_.calls, ElementsAre(each.call));
    EXPECT_THAT(Error(), Eq(0));
    EXPECT_THAT(queue_.reply(), Eq(each.reply));

    files_.status = bedrock::ErrnoToStatus(EDQUOT, "a full quota");
    Send(each.opcode, each.op_header, each.payload);
    EXPECT_THAT(Error(), Eq(EDQUOT));
    EXPECT_THAT(queue_.reply(), IsEmpty());
  }
}

TEST_F(FileSystemTest, AnOpenGivesTheNumberOfItsFile) {
  struct Case {
    uint32_t opcode;
    std::string op_header;
    std::string payload;
    std::string call;
    // What comes before the open file in the reply.
    std::string entry;
    std::string file;
  };
  std::vector<Case> cases = {
      {.opcode = FUSE_OPEN,
       .op_header = Raw(fuse_open_in{}),
       .payload = "",
       .call = "Open node 5",
       .entry = "",
       .file = "Fsync file 3"},
      {.opcode = FUSE_OPENDIR,
       .op_header = Raw(fuse_open_in{}),
       .payload = "",
       .call = "Opendir node 5",
       .entry = "",
       .file = "Fsync file 4"},
      {.opcode = FUSE_CREATE,
       .op_header = Raw(fuse_create_in{}),
       .payload = Name("n"),
       .call = "Create node 5",
       .entry = EntryBytes(S_IFREG),
       .file = "Fsync file 5"},
      {.opcode = FUSE_TMPFILE,
       .op_header = Raw(fuse_create_in{}),
       .payload = Name("/"),
       .call = "Tmpfile node 5",
       .entry = EntryBytes(S_IFREG),
       .file = "Fsync file 6"},
  };
  for (const Case &each : cases) {
    SCOPED_TRACE(each.call);
    files_.calls.clear();
    files_.status = absl::OkStatus();
    Send(each.opcode, each.op_header, each.payload);
    EXPECT_THAT(Error(), Eq(0));
    uint64_t handle = OpenedNumber(queue_.reply());
    EXPECT_THAT(queue_.reply(), Eq(each.entry + OpenBytes(handle)));
    Send(FUSE_FSYNC, AboutFile<fuse_fsync_in>(handle), "");
    EXPECT_THAT(files_.calls, ElementsAre(each.call, each.file));

    files_.status = bedrock::ErrnoToStatus(EDQUOT, "a full quota");
    Send(each.opcode, each.op_header, each.payload);
    EXPECT_THAT(Error(), Eq(EDQUOT));
    EXPECT_THAT(queue_.reply(), IsEmpty());
  }
}

// No proof tried: crux-llvm runs no coroutine, and Forgotten is one.
TEST_F(FileSystemTest, TheFileSystemIsToldOnceOfTheNodesThatAMessageForgets) {
  Send(FUSE_LOOKUP, "", Name("n"));
  Send(FUSE_LOOKUP, "", Name("n"));
  files_.calls.clear();
  std::vector<dcfs::ForgetOne> forgets = {{.nodeid = kGiven, .nlookup = 1},
                                          {.nodeid = kNode, .nlookup = 1},
                                          {.nodeid = kOther, .nlookup = 1}};
  EXPECT_THAT(Forget(forgets), Optional(IsOk()));
  EXPECT_THAT(files_.calls, ElementsAre("Forgotten node 5 node 6"));
  EXPECT_FALSE(files_.nodes.back().expired());
  // Of no node when none goes.
  EXPECT_THAT(Forget(std::span(forgets).last(1)), Optional(IsOk()));
  EXPECT_THAT(files_.calls, SizeIs(1));
  files_.status = bedrock::ErrnoToStatus(EUCLEAN, "a disk's");
  EXPECT_THAT(Forget(std::span(forgets).first(1)),
              Optional(ResultOf(&bedrock::StatusToErrno, Eq(EUCLEAN))));
  EXPECT_THAT(files_.calls,
              ElementsAre("Forgotten node 5 node 6", "Forgotten node 7"));
  EXPECT_TRUE(files_.nodes.back().expired());
}

// No proof tried: crux-llvm runs no coroutine, and a request comes by one.
TEST_F(FileSystemTest, TheFileSystemSaysWhetherForgetsComeFirst) {
  StatErrno(kNode);
  EXPECT_FALSE(server_.ForgetsFirst(serving_.slot()));
  StatErrno(kOther);
  EXPECT_TRUE(server_.ForgetsFirst(serving_.slot()));
  Send(FUSE_LOOKUP, "", Name("n"), kOther);
  EXPECT_FALSE(server_.ForgetsFirst(serving_.slot()));
}

TEST_F(FileSystemTest, ANodeIsKeptForEachReplyThatGivesIt) {
  constexpr uint64_t kGivers = 7;
  Send(FUSE_LOOKUP, "", Name("n"));
  Send(FUSE_MKNOD, MknodHeader(), Name("n"));
  Send(FUSE_MKDIR, Raw(fuse_mkdir_in{}), Name("n"));
  Send(FUSE_SYMLINK, "", Name("n") + Name("to"));
  Send(FUSE_LINK, LinkHeader(kOther), Name("n"));
  Send(FUSE_CREATE, Raw(fuse_create_in{}), Name("n"));
  Send(FUSE_TMPFILE, Raw(fuse_create_in{}), Name("/"));
  ASSERT_THAT(files_.nodes, SizeIs(kGivers));
  EXPECT_THAT(server_.LookupsOf(kGiven), Eq(kGivers));
  Forget(kGiven, kGivers - 1);
  EXPECT_THAT(StatErrno(kGiven), Eq(0));
  std::vector<std::pair<uint64_t, uint64_t>> held;
  server_.ForEachNode([&held](uint64_t id, FakeNode &node, uint64_t lookups) {
    EXPECT_THAT(node.id, Eq(id));
    held.emplace_back(id, lookups);
  });
  EXPECT_THAT(held, UnorderedElementsAre(Pair(kNode, 1), Pair(kOther, 1),
                                         Pair(kGiven, 1)));
  // The last one that was given is the one that counts.
  EXPECT_FALSE(files_.nodes.back().expired());
  Forget(kGiven, 1);
  EXPECT_THAT(StatErrno(kGiven), Eq(ESTALE));
  EXPECT_TRUE(files_.nodes.back().expired());
}

// No proof tried: crux-llvm runs no coroutine, and a request comes by one.
TEST_F(FileSystemTest, AFileOpenedForWritingMayChangeUnseenUntilItIsForgotten) {
  struct Case {
    std::string_view name;
    uint32_t flags;
    std::optional<int32_t> backing_id;
    bool unseen;
  };
  for (const Case &each : {
           Case{.name = "read",
                .flags = O_RDONLY | O_TRUNC,
                .backing_id = kCount,
                .unseen = false},
           Case{.name = "written by requests",
                .flags = O_RDWR,
                .backing_id = std::nullopt,
                .unseen = false},
           Case{.name = "written",
                .flags = O_WRONLY,
                .backing_id = kCount,
                .unseen = true},
           Case{.name = "read and written",
                .flags = O_RDWR | O_APPEND,
                .backing_id = kCount,
                .unseen = true},
       }) {
    SCOPED_TRACE(each.name);
    files_.backing_id = each.backing_id;
    fuse_open_in to_open = {};
    to_open.flags = each.flags;
    fuse_create_in to_create = {};
    to_create.flags = each.flags;
    // Opens kGiven by a request, and returns the file's number.
    auto open = [&](uint32_t opcode) {
      if (opcode == FUSE_OPEN) {
        Send(FUSE_LOOKUP, "", Name("n"));
        Send(FUSE_OPEN, Raw(to_open), "", kGiven);
      } else {
        Send(opcode, Raw(to_create),
             Name(opcode == FUSE_CREATE ? "n" : "/"));
      }
      EXPECT_THAT(Error(), Eq(0));
      return OpenedNumber(queue_.reply());
    };
    for (uint32_t opcode : {FUSE_OPEN, FUSE_CREATE, FUSE_TMPFILE}) {
      SCOPED_TRACE(opcode);
      EXPECT_FALSE(server_.MayChangeUnseen(kGiven));
      uint64_t handle = open(opcode);
      EXPECT_THAT(server_.MayChangeUnseen(kGiven), Eq(each.unseen));
      Send(FUSE_RELEASE, AboutFile<fuse_release_in>(handle), "", kGiven);
      EXPECT_THAT(server_.MayChangeUnseen(kGiven), Eq(each.unseen));
      Forget(kGiven, 1);
      EXPECT_FALSE(server_.MayChangeUnseen(kGiven));
    }
  }
}

TEST_F(FileSystemTest, ANameThatDoesNotExistHoldsNothing) {
  files_.gives = 0;
  files_.gives_null = true;
  Send(FUSE_LOOKUP, "", Name("n"));
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(queue_.reply(),
              Eq(Text(dcfs::EncodeEntry(Wire(EntryOf(0, S_IFREG))))));
  EXPECT_THAT(StatErrno(0), Eq(ESTALE));
}

// No proof: not tried, as the proofs have no stand-ins for what the server is
// made of, ringwork and Abseil.
TEST_F(FileSystemTest, AnEntryMayBeOfEachTypeThatLinuxHas) {
  constexpr std::array<mode_t, 7> kTypes = {S_IFREG, S_IFDIR, S_IFLNK, S_IFCHR,
                                            S_IFBLK, S_IFIFO, S_IFSOCK};
  for (mode_t type : kTypes) {
    SCOPED_TRACE(type);
    files_.gives_type = type;
    Send(FUSE_LOOKUP, "", Name("n"));
    EXPECT_THAT(queue_.reply(), Eq(EntryBytes(type)));
  }
}

// No proof tried, as above.
TEST_F(FileSystemTest, AReplyThatItsRoomIsTooSmallForIsRefused) {
  dcfs::DecodedRequest request = {.header = {.nodeid = kNode},
                                  .body = dcfs::GetattrRequest{}};
  std::array<char, 1> room = {};
  co::Request<absl::StatusOr<size_t>> answer(queue_,
                                             server_.Answer(request, room));
  answer.Start();
  EXPECT_THAT(answer.result(), Optional(ResultOf(ErrnoOf, Eq(EIO))));
}

// The server's own file has this number, so no entry of a file system may.
class ReservedNumberTest : public FileSystemTest,
                           public ::testing::WithParamInterface<uint32_t> {};

// No proof tried: the proofs have no stand-ins for what the server is made of.
// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(ReservedNumberTest, AnEntryWithItIsRefused) {
  files_.gives = OwnFile::kNode;
  files_.names = {"n"};
  switch (GetParam()) {
    case FUSE_LOOKUP:
      Send(FUSE_LOOKUP, "", Name("n"));
      break;
    case FUSE_CREATE:
      Send(FUSE_CREATE, Raw(fuse_create_in{}), Name("n"));
      break;
    default:
      Send(FUSE_READDIRPLUS, ReadHeader(first_file_, kPayloadSize), "");
  }
  EXPECT_THAT(Error(), Eq(EIO));
  EXPECT_THAT(StatErrno(OwnFile::kNode), Eq(ESTALE));
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro code
INSTANTIATE_TEST_SUITE_P(Ways, ReservedNumberTest,
                         ::testing::Values(FUSE_LOOKUP, FUSE_CREATE,
                                           FUSE_READDIRPLUS));

// The kernel gives each of them up without a forget.
TEST_F(FileSystemTest, AnEntryThatTheKernelRefusesIsNotKept) {
  struct Case {
    std::string what;
    uint32_t opcode;
    std::string op_header;
    uint64_t gives;
    mode_t type;
    bool null;
  };
  std::vector<Case> cases = {
      {.what = "a type that is none",
       .opcode = FUSE_LOOKUP,
       .op_header = "",
       .gives = kGiven,
       .type = S_IRUSR,
       .null = false},
      {.what = "a number without a node",
       .opcode = FUSE_LOOKUP,
       .op_header = "",
       .gives = kGiven,
       .type = S_IFREG,
       .null = true},
      {.what = "a node without a number",
       .opcode = FUSE_LOOKUP,
       .op_header = "",
       .gives = 0,
       .type = S_IFREG,
       .null = false},
      {.what = "a new name of nothing",
       .opcode = FUSE_MKNOD,
       .op_header = MknodHeader(),
       .gives = 0,
       .type = S_IFREG,
       .null = true},
      {.what = "a new name of the root",
       .opcode = FUSE_LINK,
       .op_header = LinkHeader(kOther),
       .gives = FUSE_ROOT_ID,
       .type = S_IFDIR,
       .null = false},
      {.what = "a FIFO for a file",
       .opcode = FUSE_MKNOD,
       .op_header = MknodHeader(),
       .gives = kGiven,
       .type = S_IFIFO,
       .null = false},
      {.what = "a file for a directory",
       .opcode = FUSE_MKDIR,
       .op_header = Raw(fuse_mkdir_in{}),
       .gives = kGiven,
       .type = S_IFREG,
       .null = false},
      {.what = "a link of another type than its node",
       .opcode = FUSE_LINK,
       .op_header = LinkHeader(kOther),
       .gives = kGiven,
       .type = S_IFIFO,
       .null = false},
      {.what = "a directory for an open file",
       .opcode = FUSE_CREATE,
       .op_header = Raw(fuse_create_in{}),
       .gives = kGiven,
       .type = S_IFDIR,
       .null = false},
  };
  for (const Case &each : cases) {
    SCOPED_TRACE(each.what);
    files_.gives = each.gives;
    files_.gives_type = each.type;
    files_.gives_null = each.null;
    Send(each.opcode, each.op_header, Name("n"));
    EXPECT_THAT(Error(), Eq(EIO));
    EXPECT_THAT(StatErrno(kGiven), Eq(ESTALE));
  }
  files_.gives_null = true;
  Send(FUSE_OPEN, Raw(fuse_open_in{}), "");
  EXPECT_THAT(Error(), Eq(EIO));
}

TEST_F(FileSystemTest, ARequestAboutWhatIsNotHeldComesToNoMethod) {
  struct Case {
    uint32_t opcode;
    std::string op_header;
    std::string payload;
    uint64_t node;
    int error;
  };
  std::vector<Case> cases = {
      {.opcode = FUSE_LOOKUP,
       .op_header = "",
       .payload = Name("n"),
       .node = kNone,
       .error = ESTALE},
      {.opcode = FUSE_GETATTR,
       .op_header = Raw(fuse_getattr_in{}),
       .payload = "",
       .node = kNone,
       .error = ESTALE},
      {.opcode = FUSE_GETATTR,
       .op_header = GetattrHeader(kNone),
       .payload = "",
       .node = kNode,
       .error = EBADF},
      {.opcode = FUSE_STATX,
       .op_header = Raw(fuse_statx_in{}),
       .payload = "",
       .node = kNone,
       .error = ESTALE},
      {.opcode = FUSE_STATX,
       .op_header = StatxHeader(kNone),
       .payload = "",
       .node = kNode,
       .error = EBADF},
      {.opcode = FUSE_READLINK,
       .op_header = "",
       .payload = "",
       .node = kNone,
       .error = ESTALE},
      {.opcode = FUSE_GETXATTR,
       .op_header = GetxattrHeader(kRoom),
       .payload = Name("n"),
       .node = kNone,
       .error = ESTALE},
      {.opcode = FUSE_RENAME2,
       .op_header = RenameHeader(kNone),
       .payload = Name("n") + Name("to"),
       .node = kNode,
       .error = ESTALE},
      {.opcode = FUSE_RENAME2,
       .op_header = RenameHeader(kNode),
       .payload = Name("n") + Name("to"),
       .node = kNone,
       .error = ESTALE},
      {.opcode = FUSE_LINK,
       .op_header = LinkHeader(kNone),
       .payload = Name("n"),
       .node = kNode,
       .error = ESTALE},
      {.opcode = FUSE_LINK,
       .op_header = LinkHeader(kNode),
       .payload = Name("n"),
       .node = kNone,
       .error = ESTALE},
      {.opcode = FUSE_READ,
       .op_header = AboutFile<fuse_read_in>(kNone),
       .payload = "",
       .node = kNode,
       .error = EBADF},
      {.opcode = FUSE_READDIR,
       .op_header = AboutFile<fuse_read_in>(kNone),
       .payload = "",
       .node = kNode,
       .error = EBADF},
      {.opcode = FUSE_FSYNC,
       .op_header = AboutFile<fuse_fsync_in>(kNone),
       .payload = "",
       .node = kNode,
       .error = EBADF},
      {.opcode = FUSE_COPY_FILE_RANGE,
       .op_header = CopyHeader(kNone, first_file_),
       .payload = "",
       .node = kNode,
       .error = EBADF},
      {.opcode = FUSE_COPY_FILE_RANGE,
       .op_header = CopyHeader(first_file_, kNone),
       .payload = "",
       .node = kNode,
       .error = EBADF},
      {.opcode = FUSE_RELEASE,
       .op_header = AboutFile<fuse_release_in>(kNone),
       .payload = "",
       .node = kNode,
       .error = EBADF},
      {.opcode = FUSE_RELEASEDIR,
       .op_header = AboutFile<fuse_release_in>(kNone),
       .payload = "",
       .node = kNode,
       .error = EBADF},
  };
  for (const Case &each : cases) {
    SCOPED_TRACE(each.opcode);
    Send(each.opcode, each.op_header, each.payload, each.node);
    EXPECT_THAT(Error(), Eq(each.error));
  }
  EXPECT_THAT(files_.calls, IsEmpty());
}

// An NFS client's handle outlives what the kernel holds.
TEST_F(FileSystemTest, ANodeThatIsNotHeldIsFoundAgainByItsNumber) {
  Send(FUSE_LOOKUP, "", Name("."), kGiven);
  EXPECT_THAT(files_.calls, ElementsAre("LookupId node 7"));
  EXPECT_THAT(queue_.reply(), Eq(EntryBytes(S_IFREG)));
  EXPECT_THAT(StatErrno(kGiven), Eq(0));

  files_.status = bedrock::ErrnoToStatus(ENOENT, "a node that is gone");
  Send(FUSE_LOOKUP, "", Name("."), kGiven);
  EXPECT_THAT(Error(), Eq(ENOENT));
}

TEST_F(FileSystemTest, AReleaseGivesTheOpenFileBack) {
  // The forget of the node may come first.
  Forget(kNode, 1);
  Send(FUSE_RELEASE, AboutFile<fuse_release_in>(first_file_), "");
  EXPECT_THAT(Error(), Eq(0));
  Send(FUSE_RELEASEDIR, AboutFile<fuse_release_in>(second_file_), "");
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(files_.calls, ElementsAre("Forgotten node 5", "Release file 1",
                                        "Releasedir file 2"));

  Send(FUSE_FSYNC, AboutFile<fuse_fsync_in>(first_file_), "");
  EXPECT_THAT(Error(), Eq(EBADF));
}

// The kernel waits for the reply to it, unlike to one of the device.
TEST_F(FileSystemTest, AForgetThatComesAsARequestIsAnswered) {
  Send(FUSE_LOOKUP, "", Name("n"));
  files_.calls.clear();
  // Its node is gone, though the file system could not do what follows.
  files_.status = bedrock::ErrnoToStatus(EUCLEAN, "a disk's");
  Send(FUSE_FORGET, ForgetHeader(1), "", kGiven);
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(queue_.reply(), IsEmpty());
  EXPECT_THAT(files_.calls, ElementsAre("Forgotten node 7"));
  EXPECT_THAT(StatErrno(kGiven), Eq(ESTALE));
}

// Nobody sends it again. No proof tried: crux-llvm runs no coroutine.
TEST_F(FileSystemTest, AForgetThatIsCancelledIsServedToItsEnd) {
  co::Event go_on;
  files_.go_on = &go_on;
  dcfs::DecodedRequest forget = {
      .header = {.opcode = FUSE_FORGET, .nodeid = kNode},
      .body = dcfs::ForgetRequest{.nlookup = 1}};
  co::Request<absl::StatusOr<size_t>> request(queue_,
                                              server_.Answer(forget, {}));
  request.Start();
  request.Cancel();
  queue_.inbox().FinishAnswered();
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  go_on.Set();
  queue_.inbox().FinishAnswered();
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(0)));
}

TEST_F(FileSystemTest, OnlyAnOperationNobodyServesIsNotAskedForAgain) {
  files_.status = bedrock::ErrnoToStatus(ENOSYS, "a disk's own");
  Send(FUSE_FSYNC, AboutFile<fuse_fsync_in>(first_file_), "");
  EXPECT_THAT(Error(), Eq(EOPNOTSUPP));
  Send(FUSE_BMAP, Raw(fuse_bmap_in{}), "");
  EXPECT_THAT(Error(), Eq(ENOSYS));
}

TEST_F(FileSystemTest, WhatOnlyTheDeviceGivesIsRefused) {
  Send(FUSE_INTERRUPT, Raw(fuse_interrupt_in{}), "");
  EXPECT_THAT(Error(), Eq(EIO));
  Send(FUSE_BATCH_FORGET, Raw(fuse_batch_forget_in{}), "");
  EXPECT_THAT(Error(), Eq(EIO));
  Send(FUSE_OPEN, "", "");
  EXPECT_THAT(Error(), Eq(EIO));
  EXPECT_THAT(files_.calls, IsEmpty());
}

TEST_F(FileSystemTest, ReadGivesWhatItReadAndNoMoreThanAsked) {
  files_.data = "data";
  files_.read_size = files_.data.size();
  Send(FUSE_READ, ReadHeader(first_file_, files_.data.size()), "");
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(queue_.reply(), Eq("data"));

  Send(FUSE_READ, ReadHeader(first_file_, files_.data.size() - 1), "");
  EXPECT_THAT(Error(), Eq(EIO));
  Send(FUSE_READ, ReadHeader(first_file_, kPayloadSize + 1), "");
  EXPECT_THAT(Error(), Eq(EIO));
  files_.status = bedrock::ErrnoToStatus(EBADF, "read");
  Send(FUSE_READ, ReadHeader(first_file_, files_.data.size()), "");
  EXPECT_THAT(Error(), Eq(EBADF));
}

TEST_F(FileSystemTest, AnAttributeIsGivenByTheSizeAskedFor) {
  Send(FUSE_GETXATTR, GetxattrHeader(0), Name("n"));
  EXPECT_THAT(queue_.reply(), Eq(Text(dcfs::EncodeXattrSize(kText.size()))));
  Send(FUSE_LISTXATTR, GetxattrHeader(kText.size()), "");
  EXPECT_THAT(queue_.reply(), Eq(kText));
  Send(FUSE_LISTXATTR, GetxattrHeader(kText.size() - 1), "");
  EXPECT_THAT(Error(), Eq(ERANGE));
  Send(FUSE_LISTXATTR, GetxattrHeader(kPayloadSize + 1), "");
  EXPECT_THAT(Error(), Eq(EIO));
  files_.value_size = kText.size() + 1;
  Send(FUSE_LISTXATTR, GetxattrHeader(kText.size()), "");
  EXPECT_THAT(Error(), Eq(EIO));
  files_.value_size = kPayloadSize + 1;
  Send(FUSE_READLINK, "", "");
  EXPECT_THAT(Error(), Eq(EIO));
}

// No proof tried, as above. The kernel sends none that is longer.
TEST_F(FileSystemTest, AnAttributesNameIsNoLongerThanTheLongest) {
  std::string longest(XATTR_NAME_MAX, 'n');
  Send(FUSE_GETXATTR, GetxattrHeader(kRoom), Name(longest));
  EXPECT_THAT(files_.calls, ElementsAre("Getxattr node 5 " + longest));
  EXPECT_THAT(queue_.reply(), Eq(kText));
  Send(FUSE_GETXATTR, GetxattrHeader(kRoom), Name(longest + "n"));
  EXPECT_THAT(Error(), Eq(ERANGE));
}

TEST_F(FileSystemTest, AnIoctlGivesNoMoreThanAsked) {
  Send(FUSE_IOCTL, IoctlHeader(first_file_, kText.size() - 1), "");
  EXPECT_THAT(Error(), Eq(EIO));
}

TEST_F(FileSystemTest, ADirectoryStopsAtTheEntryThatDoesNotFit) {
  files_.names = {"a", "b", "c"};
  constexpr size_t kTwo = 2 * dcfs::DirentWriter::Size(1);
  Send(FUSE_READDIR, ReadHeader(first_file_, kTwo + 1), "");
  std::array<char, kTwo> expected = {};
  dcfs::DirentWriter writer(expected);
  ASSERT_TRUE(writer.Add("a", kInode, S_IFREG, 1));
  ASSERT_TRUE(writer.Add("b", kInode, S_IFREG, 2));
  EXPECT_THAT(queue_.reply(), Eq(Text(expected)));
  EXPECT_THAT(files_.taken, Eq(2));
}

TEST_F(FileSystemTest, ADirectoryPlusCountsOnlyTheEntriesThatFit) {
  files_.names = {"a", "b"};
  constexpr size_t kOne = dcfs::DirentWriter::PlusSize(1);
  Send(FUSE_READDIRPLUS, ReadHeader(first_file_, (2 * kOne) - 1), "");
  std::array<char, kOne> expected = {};
  ASSERT_TRUE(dcfs::DirentWriter(expected).AddPlus(
      "a", Wire(EntryOf(kGiven, S_IFREG)), 1));
  EXPECT_THAT(queue_.reply(), Eq(Text(expected)));
  EXPECT_THAT(files_.taken, Eq(1));
  // Of the two that were given.
  Forget(kGiven, 1);
  EXPECT_THAT(StatErrno(kGiven), Eq(ESTALE));
}

TEST_F(FileSystemTest, ADirectoryPlusHoldsNoneOfItsDots) {
  files_.names = {".", ".."};
  Send(FUSE_READDIRPLUS, ReadHeader(first_file_, kRoom), "");
  EXPECT_THAT(files_.taken, Eq(2));
  EXPECT_THAT(StatErrno(kGiven), Eq(ESTALE));
  files_.gives_null = true;
  Send(FUSE_READDIRPLUS, ReadHeader(first_file_, kRoom), "");
  EXPECT_THAT(Error(), Eq(0));
}

TEST_F(FileSystemTest, ADirectoryPlusStopsAtAnEntryWithHalfANode) {
  files_.gives_null = true;
  files_.names = {"a"};
  Send(FUSE_READDIRPLUS, ReadHeader(first_file_, kRoom), "");
  EXPECT_THAT(Error(), Eq(EIO));
  // What came before it is given.
  files_.names = {".", "a"};
  Send(FUSE_READDIRPLUS, ReadHeader(first_file_, kRoom), "");
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(queue_.reply().size(), Eq(dcfs::DirentWriter::PlusSize(1)));
  // The kernel holds no node for one without a number.
  files_.gives = 0;
  files_.names = {"a"};
  Send(FUSE_READDIRPLUS, ReadHeader(first_file_, kRoom), "");
  EXPECT_THAT(Error(), Eq(0));
}

// The kernel would link and forget neither it nor what follows.
TEST_F(FileSystemTest, ADirectoryPlusStopsAtANameThatTheKernelRefuses) {
  for (const std::string &name :
       {std::string(), std::string("a/b"), std::string(PATH_MAX, 'a')}) {
    SCOPED_TRACE(name);
    files_.names = {name, "b"};
    Send(FUSE_READDIRPLUS, ReadHeader(first_file_, kPayloadSize), "");
    EXPECT_THAT(Error(), Eq(EIO));
    EXPECT_THAT(StatErrno(kGiven), Eq(ESTALE));
    // What came before it is given.
    files_.names = {".", name, "b"};
    Send(FUSE_READDIRPLUS, ReadHeader(first_file_, kPayloadSize), "");
    EXPECT_THAT(Error(), Eq(0));
    EXPECT_THAT(queue_.reply().size(), Eq(dcfs::DirentWriter::PlusSize(1)));
    EXPECT_THAT(StatErrno(kGiven), Eq(ESTALE));
  }
}

// And what follows it.
// No proof: fusewire has no proof of its coroutines yet. None tried.
TEST_F(FileSystemTest, ADirectoryPlusGivesTheLongestNameThatTheKernelTakes) {
  std::string longest(dcfs::kLongestName, 'a');
  files_.names = {longest, "b"};
  Send(FUSE_READDIRPLUS, ReadHeader(first_file_, kPayloadSize), "");
  EXPECT_THAT(Error(), Eq(0));
  std::string expected(dcfs::DirentWriter::PlusSize(longest.size()) +
                           dcfs::DirentWriter::PlusSize(1),
                       '\0');
  dcfs::DirentWriter writer(expected);
  ASSERT_TRUE(writer.AddPlus(longest, Wire(EntryOf(kGiven, S_IFREG)), 1));
  ASSERT_TRUE(writer.AddPlus("b", Wire(EntryOf(kGiven, S_IFREG)), 2));
  EXPECT_THAT(queue_.reply(), Eq(expected));
  // Of each.
  Forget(kGiven, 1);
  EXPECT_THAT(StatErrno(kGiven), Eq(0));
  Forget(kGiven, 1);
  EXPECT_THAT(StatErrno(kGiven), Eq(ESTALE));
}

TEST_F(FileSystemTest, ADirectorysErrorIsSeenOnlyBeforeItsFirstEntry) {
  files_.status = bedrock::ErrnoToStatus(EUCLEAN, "a disk's");
  Send(FUSE_READDIR, ReadHeader(first_file_, kRoom), "");
  EXPECT_THAT(Error(), Eq(EUCLEAN));
  files_.names = {"a"};
  Send(FUSE_READDIR, ReadHeader(first_file_, kRoom), "");
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(queue_.reply().size(), Eq(dcfs::DirentWriter::Size(1)));
}

TEST_F(FileSystemTest, AnEntryWithNoRoomIsNoEndOfTheDirectory) {
  files_.names = {"a"};
  Send(FUSE_READDIR, ReadHeader(first_file_, 1), "");
  EXPECT_THAT(Error(), Eq(EINVAL));
  Send(FUSE_READDIR, ReadHeader(first_file_, kPayloadSize + 1), "");
  EXPECT_THAT(Error(), Eq(EIO));
}

// Has no method that a file system may leave out.
struct LeastFiles {
  using Node = FakeNode;
  using OpenFile = FakeFile;

  static co::Co<absl::StatusOr<FakeEntry>> Lookup(const Header &, FakeNode &,
                                                  const dcfs::LookupRequest &) {
    FakeEntry entry = EntryOf(kNode, S_IFREG);
    entry.node = MakeNode<FakeNode>(kNode);
    co_return entry;
  }
  static co::Co<absl::StatusOr<AttrReply>> Getattr(
      const Header &, FakeNode &, FakeFile *absl_nullable,
      const dcfs::GetattrRequest &) {
    co_return Attr();
  }
};
static_assert(FileSystem<LeastFiles>);

// A file system must have these.
struct WithoutLookup {
  using Node = FakeNode;
  using OpenFile = FakeFile;
  [[maybe_unused]] static co::Co<absl::StatusOr<AttrReply>> Getattr(
      const Header &, FakeNode &, FakeFile *absl_nullable,
      const dcfs::GetattrRequest &);
};
static_assert(!FileSystem<WithoutLookup>);
// A method with a wrong argument or result is an error, not left out.
struct WrongArgument : LeastFiles {
  [[maybe_unused]] static co::Co<absl::Status> Fsync(
      const Header &, FakeNode &, const dcfs::FsyncRequest &);
};
static_assert(!FileSystem<WrongArgument>);
struct WrongResult : LeastFiles {
  [[maybe_unused]] static co::Co<absl::StatusOr<size_t>> Fsync(
      const Header &, FakeFile &, const dcfs::FsyncRequest &);
};
static_assert(!FileSystem<WrongResult>);

struct WorkingFiles : LeastFiles {
  static co::Co<absl::Status> Work() {
    co_return bedrock::ErrnoToStatus(EUCLEAN, "a disk's");
  }
};

static_assert(ServesOnly<LeastFiles>({"Lookup", "Getattr"}));
static_assert(ServesOnly<WorkingFiles>({"Lookup", "Getattr", "Work"}));
static_assert(!ServesOnly<LeastFiles>({"Lookup", "Getattr", "Open"}));
static_assert(!ServesOnly<LeastFiles>({"Lookup", "Getattr", "Opne"}));
static_assert(!ServesOnly<LeastFiles>({"Lookup"}));

// Passes on to a file system what that has, and leaves out the rest.
template <FileSystem F>
class Wrapper {
 public:
  using Node = F::Node;
  using OpenFile = F::OpenFile;

  explicit Wrapper(F &files) : files_(files) {}
  [[clang::coro_wrapper]] EntryReply<F> Lookup(
      const Header &header, Node &parent, const dcfs::LookupRequest &request) {
    return files_.Lookup(header, parent, request);
  }
  [[clang::coro_wrapper]] Reply<AttrReply> Getattr(
      const Header &header, Node &node, OpenFile *absl_nullable file,
      const dcfs::GetattrRequest &request) {
    return files_.Getattr(header, node, file, request);
  }
  [[clang::coro_wrapper]] Done Fsync(const Header &header, OpenFile &file,
                                     const dcfs::FsyncRequest &request)
    requires HasFsync<F>
  {
    return files_.Fsync(header, file, request);
  }

 private:
  F &files_;
};
static_assert(ServesOnly<Wrapper<LeastFiles>>({"Lookup", "Getattr"}));
static_assert(ServesOnly<Wrapper<FakeFileSystem>>({"Lookup", "Getattr",
                                                   "Fsync"}));

// Has besides only what gives the kernel an open file.
struct OpenableFiles : LeastFiles {
  static co::Co<absl::StatusOr<FakeOpened>> Open(const Header &, FakeNode &,
                                                 const dcfs::OpenRequest &) {
    co_return FakeOpened{.file = std::make_unique<FakeFile>(1)};
  }
};

static_assert(ServesOnly<OpenableFiles>({"Lookup", "Getattr", "Open"}));

// Has the data of its files in other files, as far as it says.
struct TransferFiles : LeastFiles {
  co::Co<absl::StatusOr<FakeOpened>> Open(const Header &, FakeNode &,
                                          const dcfs::OpenRequest &) const {
    co_return FakeOpened{.file = std::make_unique<FakeFile>(1),
                         .backing_id = backing_id,
                         .by_transfer = by_transfer};
  }
  co::Co<absl::StatusOr<size_t>> Read(const Header &, FakeFile &,
                                      const dcfs::ReadRequest &request,
                                      ReadTransfer out) {
    calls.push_back(absl::StrCat("Read ", out.size(), " at ", request.offset));
    if (!status.ok()) co_return status;
    co_return size_t{kCount};
  }
  co::Co<absl::StatusOr<uint32_t>> Write(const Header &, FakeFile &,
                                         const dcfs::WriteRequest &request,
                                         WriteTransfer data) {
    calls.push_back(absl::StrCat("Write ", data.size(), " at ", request.offset,
                                 ", ", request.data.size(), " to be seen"));
    if (!status.ok()) co_return status;
    co_return uint32_t{kCount};
  }

  std::optional<int32_t> backing_id = std::nullopt;
  // Counts only for a file system with both forms.
  bool by_transfer = false;
  absl::Status status = absl::OkStatus();
  std::vector<std::string> calls;
};
static_assert(ServesOnly<TransferFiles>({"Lookup", "Getattr", "Open",
                                         "ReadTransfer", "WriteTransfer"}));
// The kernel would ask for its writes by transfer too.
struct HalfTransferFiles : TransferFiles {
  [[maybe_unused]] static co::Co<absl::StatusOr<uint32_t>> Write(
      const Header &, FakeFile &, const dcfs::WriteRequest &);
};
static_assert(!FileSystem<HalfTransferFiles>);

// Has files of either kind.
struct MixedFiles : TransferFiles {
  using TransferFiles::Read;
  using TransferFiles::Write;

  co::Co<absl::StatusOr<size_t>> Read(const Header &, FakeFile &,
                                      const dcfs::ReadRequest &,
                                      std::span<char> out) {
    calls.emplace_back("Read data");
    co_return out.size();
  }
  co::Co<absl::StatusOr<uint32_t>> Write(const Header &, FakeFile &,
                                         const dcfs::WriteRequest &request) {
    calls.push_back(absl::StrCat("Write ", Text(request.data)));
    co_return uint32_t{1};
  }
};
static_assert(ServesOnly<MixedFiles>({"Lookup", "Getattr", "Open", "Read",
                                      "ReadTransfer", "Write",
                                      "WriteTransfer"}));

// The parameter: whether the kernel leaves the data in pages.
class TransferTest : public ::testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    // Any file: nothing reads it.
    std::string path = ::testing::TempDir() + "/passed.XXXXXX";
    ASSERT_OK_AND_ASSIGN(device_, bedrock::syscalls::mkstemp(path));
    serving_.Start();
    fuse_open_out opened = Open();
    ASSERT_THAT(opened.open_flags, Eq(FOPEN_IO_URING_ZERO_COPY));
    file_ = opened.fh;
  }

  fuse_open_out Open() {
    queue_.Send(FUSE_OPEN, kUnique, Raw(fuse_open_in{}), "", FUSE_ROOT_ID);
    std::array<char, sizeof(fuse_open_out)> opened = {};
    std::ranges::copy(queue_.reply().substr(0, opened.size()), opened.begin());
    return std::bit_cast<fuse_open_out>(opened);
  }
  // The errno of a request with `size` bytes of data for the server.
  int Send(uint32_t opcode, std::string_view op_header, uint32_t size) {
    if (GetParam()) {
      queue_.SendPages(opcode, op_header, size, /*offset=*/0);
    } else {
      queue_.Send(opcode, kUnique, op_header, std::string(size, 'd'), kNode);
    }
    return -queue_.reply_header().error;
  }

  bedrock::FileDescriptor device_;
  FakeQueue queue_;
  TransferFiles files_;
  FakeNode root_{FUSE_ROOT_ID};
  FileSystemServer<TransferFiles> server_{files_, root_};
  ServingSlot serving_{queue_, device_, 0, kPayloadSize, server_};
  uint64_t file_ = kNone;
};
// NOLINTNEXTLINE(modernize-type-traits): gtest macro code
INSTANTIATE_TEST_SUITE_P(Places, TransferTest, ::testing::Bool());

// No proof tried, here and below: these are coroutines over ringwork and
// liburing, and the proofs have no stand-ins for those.
// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(TransferTest, AReadGivesOnlyHowMuchItRead) {
  // chosen: more than what is read.
  constexpr uint32_t kSize = kCount + 1;
  auto read = [this](uint64_t file, size_t size) {
    return Send(FUSE_READ, ReadHeader(file, size), /*size=*/0);
  };
  EXPECT_THAT(read(file_, kSize), Eq(0));
  EXPECT_THAT(queue_.reply_header().len, Eq(sizeof(fuse_out_header) + kCount));
  EXPECT_THAT(files_.calls, ElementsAre(absl::StrCat("Read ", kSize, " at 0")));

  EXPECT_THAT(read(file_, kCount - 1), Eq(EIO));
  EXPECT_THAT(read(kNone, kSize), Eq(EBADF));
  files_.status = bedrock::ErrnoToStatus(ENOSPC, "read");
  EXPECT_THAT(read(file_, kSize), Eq(ENOSPC));
}

// No proof tried: see above.
// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(TransferTest, AWriteGivesHowMuchItWrote) {
  // chosen: more than what is written, and an offset that is neither.
  constexpr uint32_t kSize = kCount + 1;
  constexpr uint64_t kOffset = kCount + 2;
  fuse_write_in in = {};
  in.fh = file_;
  in.size = kSize;
  in.offset = kOffset;
  EXPECT_THAT(Send(FUSE_WRITE, Raw(in), kSize), Eq(0));
  EXPECT_THAT(queue_.reply(), Eq(Text(dcfs::EncodeWritten(kCount))));
  EXPECT_THAT(files_.calls,
              ElementsAre(absl::StrCat("Write ", kSize, " at ", kOffset,
                                       ", 0 to be seen")));
  // The kernel's two sizes differ.
  EXPECT_THAT(Send(FUSE_WRITE, Raw(in), kSize + 1), Eq(EIO));
  in.fh = kNone;
  EXPECT_THAT(Send(FUSE_WRITE, Raw(in), kSize), Eq(EBADF));
}

// No proof tried: see above.
TEST(MixedFilesTest, AnOpenPicksTheFormForItsFile) {
  FakeQueue queue;
  MixedFiles files;
  FakeNode root(FUSE_ROOT_ID);
  FileSystemServer<MixedFiles> server(files, root);
  // Any file: nothing reads it.
  std::string path = ::testing::TempDir() + "/mixed.XXXXXX";
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::mkstemp(path));
  ServingSlot serving(queue, device, 0, kPayloadSize, server);
  serving.Start();
  auto open_read_and_write = [&](bool by_transfer) {
    files.by_transfer = by_transfer;
    queue.Send(FUSE_OPEN, kUnique, Raw(fuse_open_in{}), "", FUSE_ROOT_ID);
    std::array<char, sizeof(fuse_open_out)> bytes = {};
    std::ranges::copy(queue.reply().substr(0, bytes.size()), bytes.begin());
    auto opened = std::bit_cast<fuse_open_out>(bytes);
    queue.Send(FUSE_READ, kUnique, ReadHeader(opened.fh, 1), "", kNode);
    fuse_write_in in = {};
    in.fh = opened.fh;
    in.size = 1;
    queue.Send(FUSE_WRITE, kUnique, Raw(in), "d", kNode);
    return opened;
  };
  EXPECT_THAT(open_read_and_write(/*by_transfer=*/false).open_flags, Eq(0));
  EXPECT_THAT(files.calls, ElementsAre("Read data", "Write d"));
  files.calls.clear();
  fuse_open_out opened = open_read_and_write(/*by_transfer=*/true);
  EXPECT_THAT(opened.open_flags, Eq(FOPEN_IO_URING_ZERO_COPY));
  EXPECT_THAT(files.calls,
              ElementsAre("Read 1 at 0", "Write 1 at 0, 0 to be seen"));
  fuse_release_in release = {};
  release.fh = opened.fh;
  queue.Send(FUSE_RELEASE, kUnique, Raw(release), "", kNode);
  EXPECT_THAT(queue.reply_header().error, Eq(0));
  queue.Send(FUSE_READ, kUnique, ReadHeader(opened.fh, 1), "", kNode);
  EXPECT_THAT(queue.reply_header().error, Eq(-EBADF));

  // The kernel refuses an open that asks for both
  // (fs/fuse/iomode.c:fuse_file_passthrough_open, Linux v7.3).
  files.backing_id = kCount;
  EXPECT_THAT(open_read_and_write(/*by_transfer=*/true).open_flags,
              Eq(FOPEN_PASSTHROUGH));
}

// No proof tried: a proof of a constant would repeat it.
TEST(FileSystemServerTest, ZeroCopyIsForAFileSystemThatTakesTransfers) {
  FakeNode root(FUSE_ROOT_ID);
  FakeFileSystem all;
  EXPECT_FALSE(FileSystemServer(all, root).zero_copy());
  TransferFiles transfers;
  EXPECT_TRUE(FileSystemServer(transfers, root).zero_copy());
}

// What the work of an `F` ends with, which does not wait.
template <FileSystem F>
std::optional<absl::Status> Work() {
  FakeNode root(FUSE_ROOT_ID);
  F files;
  FileSystemServer server(files, root);
  FakeQueue queue;
  co::Request<absl::Status> work(queue, server.Work());
  work.Start();
  return work.result();
}

// No proof tried: crux-llvm runs no coroutine.
TEST(FileSystemServerTest, TheWorkOfTheServerIsThatOfTheFileSystem) {
  EXPECT_THAT(Work<LeastFiles>(), Optional(IsOk()));
  EXPECT_THAT(Work<WorkingFiles>(),
              Optional(ResultOf(&bedrock::StatusToErrno, Eq(EUCLEAN))));
}

// Each method that gives a node awaits `steps` coroutines that never wait, and
// then sets `given`.
struct SteppingFiles {
  using Node = FakeNode;
  using OpenFile = FakeFile;

  static co::Co<absl::Status> Step() { co_return absl::OkStatus(); }
  co::Co<absl::StatusOr<FakeEntry>> Give() {
    for (unsigned step = 0; step < steps; ++step) {
      CO_RETURN_IF_ERROR(co_await Step());
    }
    FakeEntry entry = EntryOf(kNode, S_IFREG);
    entry.node = MakeNode<FakeNode>(kNode);
    given = true;
    co_return entry;
  }
  [[clang::coro_wrapper]] co::Co<absl::StatusOr<FakeEntry>> Lookup(
      const Header &, FakeNode &, const dcfs::LookupRequest &) {
    return Give();
  }
  [[clang::coro_wrapper]] co::Co<absl::StatusOr<FakeEntry>> LookupId(
      const Header &, uint64_t) {
    return Give();
  }
  static co::Co<absl::StatusOr<AttrReply>> Getattr(
      const Header &, FakeNode &, FakeFile *absl_nullable,
      const dcfs::GetattrRequest &) {
    co_return Attr();
  }
  static co::Co<absl::StatusOr<FakeOpened>> Opendir(
      const Header &, FakeNode &, const dcfs::OpendirRequest &) {
    co_return FakeOpened{.file = std::make_unique<FakeFile>(1)};
  }
  co::Generator<DirEntryPlus<FakeNode>> Readdirplus(
      const Header &, FakeFile &, const dcfs::ReaddirplusRequest &) {
    absl::StatusOr<FakeEntry> entry = co_await Give();
    if (!entry.ok()) co_return entry.status();
    co_yield {.name = "n", .entry = *std::move(entry), .next_offset = 1};
    co_return absl::OkStatus();
  }

  unsigned steps = 0;
  bool given = false;
};

// Sends the request of `opcode` for `name` or for a whole directory, whose
// method takes `steps`, and looks whenever the thread is free for another.
void ExpectCountAtOnce(const bedrock::FileDescriptor &device, uint32_t opcode,
                       std::string_view name, unsigned steps) {
  SteppingFiles files = {.steps = steps};
  FakeNode root(FUSE_ROOT_ID);
  FileSystemServer server(files, root);
  FakeQueue queue;
  ServingSlot serving(queue, device, 0, kPayloadSize, server);
  serving.Start();
  queue.Send(FUSE_OPENDIR, kUnique, Raw(fuse_open_in{}), "", FUSE_ROOT_ID);
  std::string op_header;
  if (opcode == FUSE_READDIRPLUS) {
    op_header = ReadHeader(OpenedNumber(queue.reply()), kPayloadSize);
  }
  queue.Send(opcode, kUnique, op_header, name, FUSE_ROOT_ID);
  while (!files.given) {
    EXPECT_THAT(server.LookupsOf(kNode), Eq(0));
    ASSERT_TRUE(queue.turns().any_put_off());
    queue.turns().RunPutOff();
  }
  EXPECT_THAT(server.LookupsOf(kNode), Eq(1));
  while (queue.turns().any_put_off()) queue.turns().RunPutOff();
}

// Wherever the turn of the method ends, for a turn is a number of steps. The
// server has a coroutine of its own for each of the three.
// No proof tried: crux-llvm runs no coroutine.
TEST(FileSystemServerTest, NothingRunsBetweenAMethodAndTheCountOfItsNode) {
  std::string path = ::testing::TempDir() + "/device.XXXXXX";
  // Any file: nothing reads it.
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::mkstemp(path));
  std::vector<std::pair<uint32_t, std::string>> requests = {
      {FUSE_LOOKUP, Name("n")},
      {FUSE_LOOKUP, Name(".")},
      {FUSE_READDIRPLUS, ""}};
  for (const auto &[opcode, name] : requests) {
    for (unsigned steps = 0; steps <= co::Turns::kHandovers; ++steps) {
      SCOPED_TRACE(absl::StrCat("opcode ", opcode, " ", steps, " steps"));
      ExpectCountAtOnce(device, opcode, name, steps);
    }
  }
}

// Serves an `F`, of which the kernel has looked up kNode.
template <FileSystem F>
class Served {
 public:
  void Start() {
    std::string path = ::testing::TempDir() + "/device.XXXXXX";
    ASSERT_OK_AND_ASSIGN(device_, bedrock::syscalls::mkstemp(path));
    serving_.Start();
    ASSERT_THAT(Send(FUSE_LOOKUP, "", Name("n"), FUSE_ROOT_ID), Eq(0));
  }
  // The errno of the reply, which is then in Reply().
  int Send(uint32_t opcode, std::string_view op_header,
           std::string_view payload, uint64_t node = kNode) {
    queue_.Send(opcode, kUnique, op_header, payload, node);
    return -queue_.reply_header().error;
  }
  std::string Reply() const { return std::string(queue_.reply()); }

 private:
  // Any file: nothing reads it.
  bedrock::FileDescriptor device_;
  FakeQueue queue_;
  F files_;
  FakeNode root_{FUSE_ROOT_ID};
  FileSystemServer<F> server_{files_, root_};
  ServingSlot serving_{queue_, device_, 0, kPayloadSize, server_};
};

// Tests of the way from the decoder to the reply in a slot, which the proof of
// one answer leaves out (//proofs:file_system_proof_test). That a file system
// has to have a method, or the right one, the compiler proves above.
TEST(UnservedTest, AnOperationWithoutAMethodHasTheAnswerOfALinuxFileSystem) {
  Served<LeastFiles> files;
  ASSERT_NO_FATAL_FAILURE(files.Start());
  struct Case {
    uint32_t opcode;
    std::string op_header;
    std::string payload;
    int error;
  };
  std::vector<Case> cases = {
      {.opcode = FUSE_MKNOD,
       .op_header = MknodHeader(),
       .payload = Name("n"),
       .error = EPERM},
      {.opcode = FUSE_MKDIR,
       .op_header = Raw(fuse_mkdir_in{}),
       .payload = Name("n"),
       .error = EPERM},
      {.opcode = FUSE_SYMLINK,
       .op_header = "",
       .payload = Name("n") + Name("to"),
       .error = EPERM},
      {.opcode = FUSE_LINK,
       .op_header = LinkHeader(kNode),
       .payload = Name("n"),
       .error = EPERM},
      {.opcode = FUSE_UNLINK,
       .op_header = "",
       .payload = Name("n"),
       .error = EPERM},
      {.opcode = FUSE_RMDIR,
       .op_header = "",
       .payload = Name("n"),
       .error = EPERM},
      {.opcode = FUSE_RENAME2,
       .op_header = RenameHeader(kNode),
       .payload = Name("n") + Name("to"),
       .error = EPERM},
      {.opcode = FUSE_SETATTR,
       .op_header = Raw(fuse_setattr_in{}),
       .payload = "",
       .error = EPERM},
      {.opcode = FUSE_STATX,
       .op_header = Raw(fuse_statx_in{}),
       .payload = "",
       .error = ENOSYS},
      {.opcode = FUSE_READLINK,
       .op_header = "",
       .payload = "",
       .error = EINVAL},
      {.opcode = FUSE_ACCESS,
       .op_header = Raw(fuse_access_in{}),
       .payload = "",
       .error = ENOSYS},
      {.opcode = FUSE_SYNCFS,
       .op_header = Raw(fuse_syncfs_in{}),
       .payload = "",
       .error = ENOSYS},
      {.opcode = FUSE_GETXATTR,
       .op_header = GetxattrHeader(0),
       .payload = Name("user.a"),
       .error = ENOSYS},
      {.opcode = FUSE_LISTXATTR,
       .op_header = GetxattrHeader(0),
       .payload = "",
       .error = ENOSYS},
      {.opcode = FUSE_SETXATTR,
       .op_header = SetxattrHeader(),
       .payload = Name("user.a") + "v",
       .error = ENOSYS},
      {.opcode = FUSE_REMOVEXATTR,
       .op_header = "",
       .payload = Name("user.a"),
       .error = ENOSYS},
      {.opcode = FUSE_OPEN,
       .op_header = Raw(fuse_open_in{}),
       .payload = "",
       .error = EOPNOTSUPP},
      {.opcode = FUSE_OPENDIR,
       .op_header = Raw(fuse_open_in{}),
       .payload = "",
       .error = EOPNOTSUPP},
      {.opcode = FUSE_CREATE,
       .op_header = Raw(fuse_create_in{}),
       .payload = Name("n"),
       .error = ENOSYS},
      {.opcode = FUSE_TMPFILE,
       .op_header = Raw(fuse_create_in{}),
       .payload = Name("/"),
       .error = ENOSYS},
  };
  for (const Case &request : cases) {
    SCOPED_TRACE(request.opcode);
    EXPECT_THAT(files.Send(request.opcode, request.op_header, request.payload),
                Eq(request.error));
  }
  // An NFS client's, of a node that the kernel has forgotten.
  EXPECT_THAT(files.Send(FUSE_LOOKUP, "", Name("."), kOther), Eq(ESTALE));
  EXPECT_THAT(files.Send(FUSE_STATFS, "", ""), Eq(0));
  EXPECT_THAT(files.Reply(), Eq(Text(dcfs::EncodeStatfs(NoStatistics()))));
}

TEST(UnservedTest, SoDoesOneAboutAnOpenFile) {
  Served<OpenableFiles> files;
  ASSERT_NO_FATAL_FAILURE(files.Start());
  ASSERT_THAT(files.Send(FUSE_OPEN, Raw(fuse_open_in{}), ""), Eq(0));
  // The first that this server numbers.
  uint64_t file = OpenedNumber(files.Reply());
  struct Case {
    uint32_t opcode;
    std::string op_header;
    std::string payload;
    int error;
  };
  std::vector<Case> cases = {
      {.opcode = FUSE_READ,
       .op_header = ReadHeader(file, 1),
       .payload = "",
       .error = EINVAL},
      {.opcode = FUSE_WRITE,
       .op_header = WriteHeader(file, 1),
       .payload = "d",
       .error = EINVAL},
      {.opcode = FUSE_COPY_FILE_RANGE,
       .op_header = CopyHeader(file, file),
       .payload = "",
       .error = ENOSYS},
      {.opcode = FUSE_LSEEK,
       .op_header = AboutFile<fuse_lseek_in>(file),
       .payload = "",
       .error = ENOSYS},
      {.opcode = FUSE_IOCTL,
       .op_header = AboutFile<fuse_ioctl_in>(file),
       .payload = "",
       .error = ENOTTY},
      {.opcode = FUSE_FALLOCATE,
       .op_header = AboutFile<fuse_fallocate_in>(file),
       .payload = "",
       .error = ENOSYS},
      {.opcode = FUSE_FSYNC,
       .op_header = AboutFile<fuse_fsync_in>(file),
       .payload = "",
       .error = EINVAL},
      {.opcode = FUSE_FSYNCDIR,
       .op_header = AboutFile<fuse_fsync_in>(file),
       .payload = "",
       .error = EINVAL},
      {.opcode = FUSE_FLUSH,
       .op_header = AboutFile<fuse_flush_in>(file),
       .payload = "",
       .error = ENOSYS},
      {.opcode = FUSE_GETLK,
       .op_header = AboutFile<fuse_lk_in>(file),
       .payload = "",
       .error = EOPNOTSUPP},
      {.opcode = FUSE_SETLKW,
       .op_header = AboutFile<fuse_lk_in>(file),
       .payload = "",
       .error = EOPNOTSUPP},
      {.opcode = FUSE_READDIR,
       .op_header = ReadHeader(file, kRoom),
       .payload = "",
       .error = ENOTDIR},
      {.opcode = FUSE_READDIRPLUS,
       .op_header = ReadHeader(file, kRoom),
       .payload = "",
       .error = ENOTDIR},
      {.opcode = FUSE_RELEASE,
       .op_header = AboutFile<fuse_release_in>(file),
       .payload = "",
       .error = 0},
      {.opcode = FUSE_RELEASE,
       .op_header = AboutFile<fuse_release_in>(file),
       .payload = "",
       .error = EBADF},
  };
  for (const Case &request : cases) {
    SCOPED_TRACE(request.opcode);
    EXPECT_THAT(files.Send(request.opcode, request.op_header, request.payload),
                Eq(request.error));
  }
}

}  // namespace
}  // namespace fusewire
