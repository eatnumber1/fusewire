// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Each request of the kernel, through a slot, to the method that answers it and
// back as a reply.
#include "fusewire/file_system.h"

#include <asm-generic/errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/time/time.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/ring_slot.h"
#include "fusewire/testonly/fake_queue.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"

namespace fusewire {
namespace {

using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::IsEmpty;

// chosen: distinct values, so that one in the wrong place shows.
constexpr uint64_t kNode = 5;
constexpr uint64_t kUnique = 42;
constexpr uint32_t kCount = 17;
constexpr uint32_t kRoom = 512;
constexpr size_t kPayloadSize = 8192;
constexpr std::string_view kText = "text";

constexpr uint64_t kInode = 8;

dcfs::EntryReply Entry() {
  dcfs::EntryReply entry = {.nodeid = kNode + 1,
                            .generation = kNode + 2,
                            .entry_timeout = absl::Seconds(1),
                            .attr_timeout = absl::Seconds(2)};
  entry.attr.st_ino = kInode;
  entry.attr.st_mode = S_IFREG;
  return entry;
}
AttrReply Attr() {
  AttrReply reply = {.timeout = absl::Seconds(kCount)};
  reply.attr.st_ino = kInode + 1;
  return reply;
}
dcfs::OpenReply Opened() {
  dcfs::OpenReply open;
  open.fh = kNode + 2;
  return open;
}
struct statvfs Stats() {
  struct statvfs stats = {};
  stats.f_bsize = kRoom;
  return stats;
}

// Writes down what is asked of it, and answers with the values above.
class FakeFileSystem final : public FileSystem {
 public:
  // The methods called, each with the node of the header.
  std::vector<std::string> calls;
  // What each returns.
  absl::Status status;
  // What Read reads, and says that it read.
  std::string data;
  size_t read_size = 0;
  // The entries of a directory, and how many the reader took.
  std::vector<std::string> names;
  size_t taken = 0;

  co::Co<absl::Status> Unlink(const Header &header,
                              const dcfs::UnlinkRequest &) override {
    co_return Called("Unlink", header);
  }
  co::Co<absl::Status> Rmdir(const Header &header,
                             const dcfs::RmdirRequest &) override {
    co_return Called("Rmdir", header);
  }
  co::Co<absl::Status> Rename(const Header &header,
                              const dcfs::RenameRequest &) override {
    co_return Called("Rename", header);
  }
  co::Co<absl::Status> Access(const Header &header,
                              const dcfs::AccessRequest &) override {
    co_return Called("Access", header);
  }
  co::Co<absl::Status> Setxattr(const Header &header,
                                const dcfs::SetxattrRequest &) override {
    co_return Called("Setxattr", header);
  }
  co::Co<absl::Status> Removexattr(const Header &header,
                                   const dcfs::RemovexattrRequest &) override {
    co_return Called("Removexattr", header);
  }
  co::Co<absl::Status> Fallocate(const Header &header,
                                 const dcfs::FallocateRequest &) override {
    co_return Called("Fallocate", header);
  }
  co::Co<absl::Status> Fsync(const Header &header,
                             const dcfs::FsyncRequest &) override {
    co_return Called("Fsync", header);
  }
  co::Co<absl::Status> Flush(const Header &header,
                             const dcfs::FlushRequest &) override {
    co_return Called("Flush", header);
  }
  co::Co<absl::Status> Release(const Header &header,
                               const dcfs::ReleaseRequest &) override {
    co_return Called("Release", header);
  }
  co::Co<absl::Status> Fsyncdir(const Header &header,
                                const dcfs::FsyncdirRequest &) override {
    co_return Called("Fsyncdir", header);
  }
  co::Co<absl::Status> Releasedir(const Header &header,
                                  const dcfs::ReleasedirRequest &) override {
    co_return Called("Releasedir", header);
  }
  co::Co<absl::StatusOr<dcfs::EntryReply>> Lookup(
      const Header &header, const dcfs::LookupRequest &) override {
    absl::Status called = Called("Lookup", header);
    if (!called.ok()) co_return called;
    co_return Entry();
  }
  co::Co<absl::StatusOr<dcfs::EntryReply>> Mknod(
      const Header &header, const dcfs::MknodRequest &) override {
    absl::Status called = Called("Mknod", header);
    if (!called.ok()) co_return called;
    co_return Entry();
  }
  co::Co<absl::StatusOr<dcfs::EntryReply>> Mkdir(
      const Header &header, const dcfs::MkdirRequest &) override {
    absl::Status called = Called("Mkdir", header);
    if (!called.ok()) co_return called;
    co_return Entry();
  }
  co::Co<absl::StatusOr<dcfs::EntryReply>> Symlink(
      const Header &header, const dcfs::SymlinkRequest &) override {
    absl::Status called = Called("Symlink", header);
    if (!called.ok()) co_return called;
    co_return Entry();
  }
  co::Co<absl::StatusOr<dcfs::EntryReply>> Link(
      const Header &header, const dcfs::LinkRequest &) override {
    absl::Status called = Called("Link", header);
    if (!called.ok()) co_return called;
    co_return Entry();
  }
  co::Co<absl::StatusOr<AttrReply>> Getattr(
      const Header &header, const dcfs::GetattrRequest &) override {
    absl::Status called = Called("Getattr", header);
    if (!called.ok()) co_return called;
    co_return Attr();
  }
  co::Co<absl::StatusOr<AttrReply>> Setattr(
      const Header &header, const dcfs::SetattrRequest &) override {
    absl::Status called = Called("Setattr", header);
    if (!called.ok()) co_return called;
    co_return Attr();
  }
  co::Co<absl::StatusOr<std::string>> Readlink(
      const Header &header, const dcfs::ReadlinkRequest &) override {
    absl::Status called = Called("Readlink", header);
    if (!called.ok()) co_return called;
    co_return std::string(kText);
  }
  co::Co<absl::StatusOr<struct statvfs>> Statfs(
      const Header &header, const dcfs::StatfsRequest &) override {
    absl::Status called = Called("Statfs", header);
    if (!called.ok()) co_return called;
    co_return Stats();
  }
  co::Co<absl::StatusOr<std::string>> Getxattr(
      const Header &header, const dcfs::GetxattrRequest &) override {
    absl::Status called = Called("Getxattr", header);
    if (!called.ok()) co_return called;
    co_return std::string(kText);
  }
  co::Co<absl::StatusOr<std::string>> Listxattr(
      const Header &header, const dcfs::ListxattrRequest &) override {
    absl::Status called = Called("Listxattr", header);
    if (!called.ok()) co_return called;
    co_return std::string(kText);
  }
  co::Co<absl::StatusOr<dcfs::OpenReply>> Open(
      const Header &header, const dcfs::OpenRequest &) override {
    absl::Status called = Called("Open", header);
    if (!called.ok()) co_return called;
    co_return Opened();
  }
  co::Co<absl::StatusOr<dcfs::OpenReply>> Opendir(
      const Header &header, const dcfs::OpendirRequest &) override {
    absl::Status called = Called("Opendir", header);
    if (!called.ok()) co_return called;
    co_return Opened();
  }
  co::Co<absl::StatusOr<CreateReply>> Create(
      const Header &header, const dcfs::CreateRequest &) override {
    absl::Status called = Called("Create", header);
    if (!called.ok()) co_return called;
    co_return CreateReply{.entry = Entry(), .open = Opened()};
  }
  co::Co<absl::StatusOr<CreateReply>> Tmpfile(
      const Header &header, const dcfs::TmpfileRequest &) override {
    absl::Status called = Called("Tmpfile", header);
    if (!called.ok()) co_return called;
    co_return CreateReply{.entry = Entry(), .open = Opened()};
  }
  co::Co<absl::StatusOr<uint32_t>> Write(const Header &header,
                                         const dcfs::WriteRequest &) override {
    absl::Status called = Called("Write", header);
    if (!called.ok()) co_return called;
    co_return uint32_t{kCount};
  }
  co::Co<absl::StatusOr<uint64_t>> CopyFileRange(
      const Header &header, const dcfs::CopyFileRangeRequest &) override {
    absl::Status called = Called("CopyFileRange", header);
    if (!called.ok()) co_return called;
    co_return uint64_t{kCount};
  }
  co::Co<absl::StatusOr<int64_t>> Lseek(const Header &header,
                                        const dcfs::LseekRequest &) override {
    absl::Status called = Called("Lseek", header);
    if (!called.ok()) co_return called;
    co_return int64_t{kCount};
  }
  co::Co<absl::StatusOr<IoctlReply>> Ioctl(
      const Header &header, const dcfs::FuseIoctlRequest &) override {
    absl::Status called = Called("Ioctl", header);
    if (!called.ok()) co_return called;
    co_return IoctlReply{.result = -EAGAIN, .out = std::string(kText)};
  }

  co::Co<absl::StatusOr<size_t>> Read(const Header &header,
                                      const dcfs::ReadRequest &,
                                      std::span<char> out) override {
    absl::Status called = Called("Read", header);
    if (!called.ok()) co_return called;
    std::ranges::copy(data, out.begin());
    co_return read_size;
  }
  co::Generator<DirEntry> Readdir(const Header &header,
                                  const dcfs::ReaddirRequest &) override {
    absl::Status called = Called("Readdir", header);
    for (const std::string &name : names) {
      co_yield DirEntry{.name = name,
                        .ino = kInode,
                        .mode = S_IFREG,
                        .next_offset = taken + 1};
      ++taken;
    }
    co_return called;
  }
  co::Generator<DirEntryPlus> Readdirplus(
      const Header &header, const dcfs::ReaddirplusRequest &) override {
    absl::Status called = Called("Readdirplus", header);
    for (const std::string &name : names) {
      co_yield DirEntryPlus{
          .name = name, .entry = Entry(), .next_offset = taken + 1};
      ++taken;
    }
    co_return called;
  }

  void Forget(std::span<const dcfs::ForgetOne> forgets) override {
    for (const dcfs::ForgetOne &forget : forgets) {
      calls.push_back(absl::StrCat("Forget ", forget.nodeid));
    }
  }
  bool ForgetsFirst() const override { return forgets_first; }
  bool forgets_first = false;

 private:
  absl::Status Called(std::string_view method, const Header &header) {
    calls.push_back(absl::StrCat(method, " ", header.nodeid));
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

std::string EntryBytes() { return Text(dcfs::EncodeEntry(Entry())); }
std::string AttrBytes() {
  return Text(dcfs::EncodeAttr(Attr().attr, Attr().timeout));
}
std::string OpenBytes() { return Text(dcfs::EncodeOpen(Opened())); }
std::string CreateBytes() {
  return Text(dcfs::EncodeCreate(Entry(), Opened()));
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
std::string ReadHeader(size_t size) {
  fuse_read_in in = {};
  in.size = static_cast<uint32_t>(size);
  return Raw(in);
}
std::string WriteHeader(size_t size) {
  fuse_write_in in = {};
  in.size = static_cast<uint32_t>(size);
  return Raw(in);
}
std::string IoctlHeader(size_t out_size) {
  fuse_ioctl_in in = {};
  in.out_size = static_cast<uint32_t>(out_size);
  return Raw(in);
}

class FileSystemTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Any file: nothing reads it.
    std::string path = ::testing::TempDir() + "/device.XXXXXX";
    ASSERT_OK_AND_ASSIGN(device_, bedrock::syscalls::mkstemp(path));
    serving_.Start();
  }

  // Sends a request, whose reply is then in queue_.
  void Send(uint32_t opcode, std::string_view op_header,
            std::string_view payload) {
    queue_.Send(opcode, kUnique, op_header, payload, kNode);
  }
  int Error() const { return -queue_.reply_header().error; }

  bedrock::FileDescriptor device_;
  FakeQueue queue_;
  FakeFileSystem files_;
  FileSystemServer server_{files_};
  RingSlot slot_{device_, 0, kPayloadSize};
  co::Request<absl::Status> serving_{queue_, slot_.Serve(server_)};
};

TEST_F(FileSystemTest, EachRequestGetsTheReplyOfItsMethod) {
  struct Case {
    uint32_t opcode;
    std::string op_header;
    std::string payload;
    std::string method;
    std::string reply;
  };
  std::vector<Case> cases = {
      {.opcode = FUSE_LOOKUP,
       .op_header = "",
       .payload = Name("n"),
       .method = "Lookup",
       .reply = EntryBytes()},
      {.opcode = FUSE_MKNOD,
       .op_header = Raw(fuse_mknod_in{}),
       .payload = Name("n"),
       .method = "Mknod",
       .reply = EntryBytes()},
      {.opcode = FUSE_MKDIR,
       .op_header = Raw(fuse_mkdir_in{}),
       .payload = Name("n"),
       .method = "Mkdir",
       .reply = EntryBytes()},
      {.opcode = FUSE_SYMLINK,
       .op_header = "",
       .payload = Name("n") + Name("to"),
       .method = "Symlink",
       .reply = EntryBytes()},
      {.opcode = FUSE_LINK,
       .op_header = Raw(fuse_link_in{}),
       .payload = Name("n"),
       .method = "Link",
       .reply = EntryBytes()},
      {.opcode = FUSE_UNLINK,
       .op_header = "",
       .payload = Name("n"),
       .method = "Unlink",
       .reply = ""},
      {.opcode = FUSE_RMDIR,
       .op_header = "",
       .payload = Name("n"),
       .method = "Rmdir",
       .reply = ""},
      {.opcode = FUSE_RENAME2,
       .op_header = Raw(fuse_rename2_in{}),
       .payload = Name("n") + Name("to"),
       .method = "Rename",
       .reply = ""},
      {.opcode = FUSE_GETATTR,
       .op_header = Raw(fuse_getattr_in{}),
       .payload = "",
       .method = "Getattr",
       .reply = AttrBytes()},
      {.opcode = FUSE_SETATTR,
       .op_header = Raw(fuse_setattr_in{}),
       .payload = "",
       .method = "Setattr",
       .reply = AttrBytes()},
      {.opcode = FUSE_READLINK,
       .op_header = "",
       .payload = "",
       .method = "Readlink",
       .reply = std::string(kText)},
      {.opcode = FUSE_ACCESS,
       .op_header = Raw(fuse_access_in{}),
       .payload = "",
       .method = "Access",
       .reply = ""},
      {.opcode = FUSE_STATFS,
       .op_header = "",
       .payload = "",
       .method = "Statfs",
       .reply = Text(dcfs::EncodeStatfs(Stats()))},
      {.opcode = FUSE_GETXATTR,
       .op_header = GetxattrHeader(kRoom),
       .payload = Name("n"),
       .method = "Getxattr",
       .reply = std::string(kText)},
      {.opcode = FUSE_LISTXATTR,
       .op_header = GetxattrHeader(kRoom),
       .payload = "",
       .method = "Listxattr",
       .reply = std::string(kText)},
      {.opcode = FUSE_SETXATTR,
       .op_header = SetxattrHeader(),
       .payload = Name("n") + "v",
       .method = "Setxattr",
       .reply = ""},
      {.opcode = FUSE_REMOVEXATTR,
       .op_header = "",
       .payload = Name("n"),
       .method = "Removexattr",
       .reply = ""},
      {.opcode = FUSE_OPEN,
       .op_header = Raw(fuse_open_in{}),
       .payload = "",
       .method = "Open",
       .reply = OpenBytes()},
      {.opcode = FUSE_OPENDIR,
       .op_header = Raw(fuse_open_in{}),
       .payload = "",
       .method = "Opendir",
       .reply = OpenBytes()},
      {.opcode = FUSE_CREATE,
       .op_header = Raw(fuse_create_in{}),
       .payload = Name("n"),
       .method = "Create",
       .reply = CreateBytes()},
      {.opcode = FUSE_TMPFILE,
       .op_header = Raw(fuse_create_in{}),
       .payload = Name("/"),
       .method = "Tmpfile",
       .reply = CreateBytes()},
      {.opcode = FUSE_WRITE,
       .op_header = WriteHeader(1),
       .payload = "d",
       .method = "Write",
       .reply = Text(dcfs::EncodeWritten(kCount))},
      {.opcode = FUSE_COPY_FILE_RANGE,
       .op_header = Raw(fuse_copy_file_range_in{}),
       .payload = "",
       .method = "CopyFileRange",
       .reply = Text(dcfs::EncodeCopied(dcfs::CopyWidth::kNarrow, kCount))},
      {.opcode = FUSE_COPY_FILE_RANGE_64,
       .op_header = Raw(fuse_copy_file_range_in{}),
       .payload = "",
       .method = "CopyFileRange",
       .reply = Text(dcfs::EncodeCopied(dcfs::CopyWidth::kWide, kCount))},
      {.opcode = FUSE_LSEEK,
       .op_header = Raw(fuse_lseek_in{}),
       .payload = "",
       .method = "Lseek",
       .reply = Text(dcfs::EncodeLseek(kCount))},
      {.opcode = FUSE_IOCTL,
       .op_header = IoctlHeader(kRoom),
       .payload = "",
       .method = "Ioctl",
       .reply = dcfs::EncodeIoctl(-EAGAIN, kText)},
      {.opcode = FUSE_FALLOCATE,
       .op_header = Raw(fuse_fallocate_in{}),
       .payload = "",
       .method = "Fallocate",
       .reply = ""},
      {.opcode = FUSE_FSYNC,
       .op_header = Raw(fuse_fsync_in{}),
       .payload = "",
       .method = "Fsync",
       .reply = ""},
      {.opcode = FUSE_FLUSH,
       .op_header = Raw(fuse_flush_in{}),
       .payload = "",
       .method = "Flush",
       .reply = ""},
      {.opcode = FUSE_RELEASE,
       .op_header = Raw(fuse_release_in{}),
       .payload = "",
       .method = "Release",
       .reply = ""},
      {.opcode = FUSE_FSYNCDIR,
       .op_header = Raw(fuse_fsync_in{}),
       .payload = "",
       .method = "Fsyncdir",
       .reply = ""},
      {.opcode = FUSE_RELEASEDIR,
       .op_header = Raw(fuse_release_in{}),
       .payload = "",
       .method = "Releasedir",
       .reply = ""},
  };
  for (const Case &each : cases) {
    SCOPED_TRACE(each.method);
    files_.calls.clear();
    files_.status = absl::OkStatus();
    Send(each.opcode, each.op_header, each.payload);
    EXPECT_THAT(files_.calls,
                ElementsAre(absl::StrCat(each.method, " ", kNode)));
    EXPECT_THAT(Error(), Eq(0));
    EXPECT_THAT(queue_.reply(), Eq(each.reply));

    files_.status = bedrock::ErrnoToStatus(EDQUOT, "a full quota");
    Send(each.opcode, each.op_header, each.payload);
    EXPECT_THAT(Error(), Eq(EDQUOT));
    EXPECT_THAT(queue_.reply(), IsEmpty());
  }
}

TEST_F(FileSystemTest, AForgetGoesToTheFileSystem) {
  dcfs::ForgetOne forget = {.nodeid = kNode, .nlookup = 1};
  server_.Forget(std::span(&forget, 1));
  EXPECT_THAT(files_.calls, ElementsAre(absl::StrCat("Forget ", kNode)));
  EXPECT_FALSE(server_.ForgetsFirst());
  files_.forgets_first = true;
  EXPECT_TRUE(server_.ForgetsFirst());
}

TEST_F(FileSystemTest, OnlyAnOperationNobodyServesIsNotAskedForAgain) {
  files_.status = bedrock::ErrnoToStatus(ENOSYS, "a disk's own");
  Send(FUSE_FSYNC, Raw(fuse_fsync_in{}), "");
  EXPECT_THAT(Error(), Eq(EOPNOTSUPP));
  Send(FUSE_BMAP, Raw(fuse_bmap_in{}), "");
  EXPECT_THAT(Error(), Eq(ENOSYS));
}

TEST_F(FileSystemTest, WhatOnlyTheDeviceGivesIsRefused) {
  Send(FUSE_FORGET, Raw(fuse_forget_in{}), "");
  EXPECT_THAT(Error(), Eq(EIO));
  Send(FUSE_OPEN, "", "");
  EXPECT_THAT(Error(), Eq(EIO));
  EXPECT_THAT(files_.calls, IsEmpty());
}

TEST_F(FileSystemTest, ReadGivesWhatItReadAndNoMoreThanAsked) {
  files_.data = "data";
  files_.read_size = files_.data.size();
  Send(FUSE_READ, ReadHeader(files_.data.size()), "");
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(queue_.reply(), Eq("data"));

  Send(FUSE_READ, ReadHeader(files_.data.size() - 1), "");
  EXPECT_THAT(Error(), Eq(EIO));
  Send(FUSE_READ, ReadHeader(kPayloadSize + 1), "");
  EXPECT_THAT(Error(), Eq(EIO));
  files_.status = bedrock::ErrnoToStatus(EBADF, "read");
  Send(FUSE_READ, ReadHeader(files_.data.size()), "");
  EXPECT_THAT(Error(), Eq(EBADF));
}

TEST_F(FileSystemTest, AnAttributeIsGivenByTheSizeAskedFor) {
  Send(FUSE_GETXATTR, GetxattrHeader(0), Name("n"));
  EXPECT_THAT(queue_.reply(), Eq(Text(dcfs::EncodeXattrSize(kText.size()))));
  Send(FUSE_LISTXATTR, GetxattrHeader(kText.size()), "");
  EXPECT_THAT(queue_.reply(), Eq(kText));
  Send(FUSE_LISTXATTR, GetxattrHeader(kText.size() - 1), "");
  EXPECT_THAT(Error(), Eq(ERANGE));
}

TEST_F(FileSystemTest, AnIoctlGivesNoMoreThanAsked) {
  Send(FUSE_IOCTL, IoctlHeader(kText.size() - 1), "");
  EXPECT_THAT(Error(), Eq(EIO));
}

TEST_F(FileSystemTest, ADirectoryStopsAtTheEntryThatDoesNotFit) {
  files_.names = {"a", "b", "c"};
  constexpr size_t kTwo = 2 * dcfs::DirentWriter::Size(1);
  Send(FUSE_READDIR, ReadHeader(kTwo + 1), "");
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
  Send(FUSE_READDIRPLUS, ReadHeader((2 * kOne) - 1), "");
  std::array<char, kOne> expected = {};
  ASSERT_TRUE(dcfs::DirentWriter(expected).AddPlus("a", Entry(), 1));
  EXPECT_THAT(queue_.reply(), Eq(Text(expected)));
  EXPECT_THAT(files_.taken, Eq(1));
}

TEST_F(FileSystemTest, ADirectorysErrorIsSeenOnlyBeforeItsFirstEntry) {
  files_.status = bedrock::ErrnoToStatus(EUCLEAN, "a disk's");
  Send(FUSE_READDIR, ReadHeader(kRoom), "");
  EXPECT_THAT(Error(), Eq(EUCLEAN));
  files_.names = {"a"};
  Send(FUSE_READDIR, ReadHeader(kRoom), "");
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(queue_.reply().size(), Eq(dcfs::DirentWriter::Size(1)));
}

TEST_F(FileSystemTest, AnEntryWithNoRoomIsNoEndOfTheDirectory) {
  files_.names = {"a"};
  Send(FUSE_READDIR, ReadHeader(1), "");
  EXPECT_THAT(Error(), Eq(EINVAL));
  Send(FUSE_READDIR, ReadHeader(kPayloadSize + 1), "");
  EXPECT_THAT(Error(), Eq(EIO));
}

}  // namespace
}  // namespace fusewire
