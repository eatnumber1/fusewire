// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_HELLO_READ_ONLY_FILE_SYSTEM_H_
#define EXAMPLES_HELLO_READ_ONLY_FILE_SYSTEM_H_

#include <sys/statvfs.h>

#include <cerrno>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/status.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/kernel_holds.h"
#include "ringwork/co.h"

namespace hello {

// Answers what a small file system that is never written need not think about.
// The methods that are not here are the ones that it has to have: the compiler
// names them. It is for a mount with MS_RDONLY, on which the kernel refuses
// nearly every change by itself.
class ReadOnlyFileSystem : public fusewire::FileSystem {
 public:
  bool ForgetsFirst() const override { return false; }

  co::Co<absl::StatusOr<fusewire::Entry>> LookupId(const Header &,
                                                   uint64_t) override {
    co_return Refused(EOPNOTSUPP);
  }
  co::Co<absl::StatusOr<fusewire::Entry>> Mknod(
      const Header &, fusewire::Node &, const dcfs::MknodRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::StatusOr<fusewire::Entry>> Mkdir(
      const Header &, fusewire::Node &, const dcfs::MkdirRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::StatusOr<fusewire::Entry>> Symlink(
      const Header &, fusewire::Node &, const dcfs::SymlinkRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::StatusOr<fusewire::Entry>> Link(
      const Header &, fusewire::Node &, fusewire::Node &,
      const dcfs::LinkRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::Status> Unlink(const Header &, fusewire::Node &,
                              const dcfs::UnlinkRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::Status> Rmdir(const Header &, fusewire::Node &,
                             const dcfs::RmdirRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::Status> Rename(const Header &, fusewire::Node &,
                              fusewire::Node &,
                              const dcfs::RenameRequest &) override {
    co_return Refused(EROFS);
  }
  // What Getattr gives, and no time at which the file was made.
  co::Co<absl::StatusOr<fusewire::StatxReply>> Statx(
      const Header &header, fusewire::Node &node,
      fusewire::OpenFile *absl_nullable file,
      const dcfs::StatxRequest &request) override;
  co::Co<absl::StatusOr<fusewire::AttrReply>> Setattr(
      const Header &, fusewire::Node &, fusewire::OpenFile *absl_nullable,
      const dcfs::SetattrRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::StatusOr<std::string>> Readlink(
      const Header &, fusewire::Node &,
      const dcfs::ReadlinkRequest &) override {
    co_return Refused(EOPNOTSUPP);
  }
  co::Co<absl::Status> Access(const Header &, fusewire::Node &,
                              const dcfs::AccessRequest &) override {
    co_return absl::OkStatus();
  }
  co::Co<absl::StatusOr<struct statvfs>> Statfs(
      const Header &header, fusewire::Node &node,
      const dcfs::StatfsRequest &request) override;
  co::Co<absl::Status> Syncfs(const Header &, fusewire::Node &,
                              const dcfs::SyncfsRequest &) override {
    co_return absl::OkStatus();
  }
  co::Co<absl::StatusOr<std::string>> Getxattr(
      const Header &, fusewire::Node &,
      const dcfs::GetxattrRequest &) override {
    co_return Refused(EOPNOTSUPP);
  }
  co::Co<absl::StatusOr<std::string>> Listxattr(
      const Header &, fusewire::Node &,
      const dcfs::ListxattrRequest &) override {
    co_return Refused(EOPNOTSUPP);
  }
  co::Co<absl::Status> Setxattr(const Header &, fusewire::Node &,
                                const dcfs::SetxattrRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::Status> Removexattr(const Header &, fusewire::Node &,
                                   const dcfs::RemovexattrRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::StatusOr<fusewire::Created>> Create(
      const Header &, fusewire::Node &, const dcfs::CreateRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::StatusOr<fusewire::Created>> Tmpfile(
      const Header &, fusewire::Node &, const dcfs::TmpfileRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::StatusOr<uint32_t>> Write(const Header &, fusewire::OpenFile &,
                                         const dcfs::WriteRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::StatusOr<uint64_t>> CopyFileRange(
      const Header &, fusewire::OpenFile &, fusewire::OpenFile &,
      const dcfs::CopyFileRangeRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::StatusOr<int64_t>> Lseek(const Header &, fusewire::OpenFile &,
                                        const dcfs::LseekRequest &) override {
    // What lseek(2) names for SEEK_DATA and SEEK_HOLE, the only ones that come
    // here, on a file system without them.
    co_return Refused(EINVAL);
  }
  co::Co<absl::StatusOr<fusewire::IoctlReply>> Ioctl(
      const Header &, fusewire::OpenFile &,
      const dcfs::FuseIoctlRequest &) override {
    co_return Refused(ENOTTY);
  }
  co::Co<absl::Status> Fallocate(const Header &, fusewire::OpenFile &,
                                 const dcfs::FallocateRequest &) override {
    co_return Refused(EROFS);
  }
  co::Co<absl::Status> Fsync(const Header &, fusewire::OpenFile &,
                             const dcfs::FsyncRequest &) override {
    co_return absl::OkStatus();
  }
  co::Co<absl::Status> Flush(const Header &, fusewire::OpenFile &,
                             const dcfs::FlushRequest &) override {
    co_return absl::OkStatus();
  }
  co::Co<absl::Status> Release(const Header &,
                               absl_nonnull std::unique_ptr<fusewire::OpenFile>,
                               const dcfs::ReleaseRequest &) override {
    co_return absl::OkStatus();
  }
  // Locks do not come here unless the answer to INIT grants them. The kernel
  // keeps them itself.
  co::Co<absl::StatusOr<std::optional<dcfs::FileLock>>> Getlk(
      const Header &, fusewire::OpenFile &,
      const dcfs::GetlkRequest &) override {
    co_return Refused(EOPNOTSUPP);
  }
  co::Co<absl::Status> Setlk(const Header &, fusewire::OpenFile &,
                             const dcfs::SetlkRequest &) override {
    co_return Refused(EOPNOTSUPP);
  }
  // Every file is always ready.
  bool Polls() const override { return false; }
  co::Co<absl::StatusOr<uint32_t>> Poll(const Header &, fusewire::OpenFile &,
                                        const dcfs::PollRequest &) override {
    co_return Refused(EOPNOTSUPP);
  }
  co::Generator<fusewire::DirEntryPlus> Readdirplus(
      const Header &, fusewire::OpenFile &,
      const dcfs::ReaddirplusRequest &) override {
    co_return Refused(EOPNOTSUPP);
  }
  co::Co<absl::Status> Fsyncdir(const Header &, fusewire::OpenFile &,
                                const dcfs::FsyncdirRequest &) override {
    co_return absl::OkStatus();
  }
  co::Co<absl::Status> Releasedir(
      const Header &, absl_nonnull std::unique_ptr<fusewire::OpenFile>,
      const dcfs::ReleasedirRequest &) override {
    co_return absl::OkStatus();
  }

 private:
  static absl::Status Refused(int error) {
    return bedrock::ErrnoToStatus(error, "a read-only file system");
  }
};

}  // namespace hello

#endif  // EXAMPLES_HELLO_READ_ONLY_FILE_SYSTEM_H_
