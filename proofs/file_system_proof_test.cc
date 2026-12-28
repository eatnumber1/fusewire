// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What a FileSystemServer answers without a word to its file system:
// crux-llvm proves it for every such request, and gtest runs it on some.
#include <sys/statvfs.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/kernel_holds.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"

namespace fusewire {
namespace {

using ::bedrock::Any32;
using ::bedrock::Any64;
using ::bedrock::Either;

// No coroutine here waits.
class NoIo final : public co::Io {
 public:
  std::optional<int> Submit(co::Operation &) override { __builtin_trap(); }
  void Cancel(co::Operation &) override { __builtin_trap(); }
  co::Inbox &inbox() override { __builtin_trap(); }
};

// A file system that does not want FUSE_POLL.
class WithoutPoll final : public FileSystem {
 public:
  bool Polls() const override { return false; }
  bool ForgetsFirst() const override { return false; }

  // Nothing here is asked.
  co::Co<absl::StatusOr<Entry>> Lookup(const Header &, Node &,
                                       const dcfs::LookupRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<Entry>> LookupId(const Header &, uint64_t) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<Entry>> Mknod(const Header &, Node &,
                                      const dcfs::MknodRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<Entry>> Mkdir(const Header &, Node &,
                                      const dcfs::MkdirRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<Entry>> Symlink(const Header &, Node &,
                                        const dcfs::SymlinkRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<Entry>> Link(const Header &, Node &, Node &,
                                     const dcfs::LinkRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Unlink(const Header &, Node &,
                              const dcfs::UnlinkRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Rmdir(const Header &, Node &,
                             const dcfs::RmdirRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Rename(const Header &, Node &, Node &,
                              const dcfs::RenameRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<AttrReply>> Getattr(
      const Header &, Node &, OpenFile *absl_nullable,
      const dcfs::GetattrRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<StatxReply>> Statx(
      const Header &, Node &, OpenFile *absl_nullable,
      const dcfs::StatxRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<AttrReply>> Setattr(
      const Header &, Node &, OpenFile *absl_nullable,
      const dcfs::SetattrRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<std::string>> Readlink(
      const Header &, Node &, const dcfs::ReadlinkRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Access(const Header &, Node &,
                              const dcfs::AccessRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<struct statvfs>> Statfs(
      const Header &, Node &, const dcfs::StatfsRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Syncfs(const Header &, Node &,
                              const dcfs::SyncfsRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<std::string>> Getxattr(
      const Header &, Node &, const dcfs::GetxattrRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<std::string>> Listxattr(
      const Header &, Node &, const dcfs::ListxattrRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Setxattr(const Header &, Node &,
                                const dcfs::SetxattrRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Removexattr(const Header &, Node &,
                                   const dcfs::RemovexattrRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<Opened>> Open(const Header &, Node &,
                                      const dcfs::OpenRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<Created>> Create(const Header &, Node &,
                                         const dcfs::CreateRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<Created>> Tmpfile(
      const Header &, Node &, const dcfs::TmpfileRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<size_t>> Read(const Header &, OpenFile &,
                                      const dcfs::ReadRequest &,
                                      std::span<char>) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<uint32_t>> Write(const Header &, OpenFile &,
                                         const dcfs::WriteRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<uint64_t>> CopyFileRange(
      const Header &, OpenFile &, OpenFile &,
      const dcfs::CopyFileRangeRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<int64_t>> Lseek(const Header &, OpenFile &,
                                        const dcfs::LseekRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<IoctlReply>> Ioctl(
      const Header &, OpenFile &, const dcfs::FuseIoctlRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Fallocate(const Header &, OpenFile &,
                                 const dcfs::FallocateRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Fsync(const Header &, OpenFile &,
                             const dcfs::FsyncRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Flush(const Header &, OpenFile &,
                             const dcfs::FlushRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Release(const Header &,
                               absl_nonnull std::unique_ptr<OpenFile>,
                               const dcfs::ReleaseRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<std::optional<dcfs::FileLock>>> Getlk(
      const Header &, OpenFile &, const dcfs::GetlkRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Setlk(const Header &, OpenFile &,
                             const dcfs::SetlkRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<uint32_t>> Poll(const Header &, OpenFile &,
                                        const dcfs::PollRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::StatusOr<Opened>> Opendir(
      const Header &, Node &, const dcfs::OpendirRequest &) override {
    co_return Unasked();
  }
  co::Generator<DirEntry> Readdir(const Header &, OpenFile &,
                                  const dcfs::ReaddirRequest &) override {
    co_return Unasked();
  }
  co::Generator<DirEntryPlus> Readdirplus(
      const Header &, OpenFile &, const dcfs::ReaddirplusRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Fsyncdir(const Header &, OpenFile &,
                                const dcfs::FsyncdirRequest &) override {
    co_return Unasked();
  }
  co::Co<absl::Status> Releasedir(const Header &,
                                  absl_nonnull std::unique_ptr<OpenFile>,
                                  const dcfs::ReleasedirRequest &) override {
    co_return Unasked();
  }

 private:
  static absl::Status Unasked() { __builtin_trap(); }
};

// The kernel asks no more after an ENOSYS (fs/fuse/poll.c:fuse_file_poll, Linux
// v7.3.9; fs/fuse/file.c in v6.18.68).
PROVED_TEST(FileSystemProof, WithoutPollTheAnswerIsThatNobodyServesIt) {
  NoIo io;
  WithoutPoll file_system;
  // No request here is of the root.
  std::shared_ptr<Node> no_root;
  FileSystemServer server(file_system, no_root);
  dcfs::PollRequest poll = {.fh = Any64("fh"),
                            .kernel_handle = Any64("kernel_handle"),
                            .events = Any32("events"),
                            .waits = Either("waits")};
  dcfs::DecodedRequest decoded = {.header = {}, .body = poll};
  std::array<char, dcfs::kFusePollOutSize> reply = {};
  co::Request<absl::StatusOr<size_t>> request(io,
                                              server.Answer(decoded, reply));
  request.Start();
  const std::optional<absl::StatusOr<size_t>> &answer = request.result();
  EXPECT_TRUE(answer.has_value());
  if (!answer.has_value()) return;
  absl::StatusOr<int> error = bedrock::GetErrnoFromStatus(answer->status());
  EXPECT_TRUE(error.ok());
  EXPECT_EQ(*error, ENOSYS);
  SOMETIMES(poll.waits);
}

}  // namespace
}  // namespace fusewire
