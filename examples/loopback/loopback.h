// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_LOOPBACK_LOOPBACK_H_
#define EXAMPLES_LOOPBACK_LOOPBACK_H_

// A file system that serves an existing directory and passes every operation
// on to it. It keeps no data and no attributes, so each answer is the served
// directory's own at that moment. It is the example of a file system on this
// library: to write another, replace the methods and keep serve.cc.

#include <sys/statvfs.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "examples/loopback/closer.h"
#include "examples/loopback/source_nodes.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "fusewire/kernel_holds.h"
#include "ringwork/co.h"

namespace loopback {

// What a method can ask the ring for it awaits there, and the rest runs on the
// pool in one piece. As on the source's own file system, a signal does not end
// an operation early: each is shielded.
class Loopback final : public fusewire::FileSystem {
 public:
  // Serves the root of `nodes`. Both outlive this.
  Loopback(SourceNodes &nodes, Closer &closer)
      : nodes_(nodes), closer_(closer) {}

  // What to answer the kernel's INIT with.
  absl::StatusOr<dcfs::InitChoice> Init(const dcfs::InitOffer &offer) const;

  co::Co<absl::StatusOr<fusewire::Entry>> Lookup(
      const Header &header, fusewire::Node &parent,
      const dcfs::LookupRequest &request) override;
  co::Co<absl::StatusOr<fusewire::Entry>> LookupId(const Header &header,
                                                   uint64_t id) override;
  co::Co<absl::StatusOr<fusewire::Entry>> Mknod(
      const Header &header, fusewire::Node &parent,
      const dcfs::MknodRequest &request) override;
  co::Co<absl::StatusOr<fusewire::Entry>> Mkdir(
      const Header &header, fusewire::Node &parent,
      const dcfs::MkdirRequest &request) override;
  co::Co<absl::StatusOr<fusewire::Entry>> Symlink(
      const Header &header, fusewire::Node &parent,
      const dcfs::SymlinkRequest &request) override;
  co::Co<absl::StatusOr<fusewire::Entry>> Link(
      const Header &header, fusewire::Node &node, fusewire::Node &parent,
      const dcfs::LinkRequest &request) override;
  co::Co<absl::Status> Unlink(const Header &header, fusewire::Node &parent,
                              const dcfs::UnlinkRequest &request) override;
  co::Co<absl::Status> Rmdir(const Header &header, fusewire::Node &parent,
                             const dcfs::RmdirRequest &request) override;
  co::Co<absl::Status> Rename(const Header &header, fusewire::Node &old_parent,
                              fusewire::Node &new_parent,
                              const dcfs::RenameRequest &request) override;

  bool ForgetsFirst() const override { return false; }

  co::Co<absl::StatusOr<fusewire::AttrReply>> Getattr(
      const Header &header, fusewire::Node &node,
      fusewire::OpenFile *absl_nullable file,
      const dcfs::GetattrRequest &request) override;
  co::Co<absl::StatusOr<fusewire::StatxReply>> Statx(
      const Header &header, fusewire::Node &node,
      fusewire::OpenFile *absl_nullable file,
      const dcfs::StatxRequest &request) override;
  co::Co<absl::StatusOr<fusewire::AttrReply>> Setattr(
      const Header &header, fusewire::Node &node,
      fusewire::OpenFile *absl_nullable file,
      const dcfs::SetattrRequest &request) override;
  co::Co<absl::StatusOr<std::string>> Readlink(
      const Header &header, fusewire::Node &node,
      const dcfs::ReadlinkRequest &request) override;
  // Never asked: the mount has default_permissions.
  co::Co<absl::Status> Access(const Header &header, fusewire::Node &node,
                              const dcfs::AccessRequest &request) override;
  co::Co<absl::StatusOr<struct statvfs>> Statfs(
      const Header &header, fusewire::Node &node,
      const dcfs::StatfsRequest &request) override;
  // Synchronizes the file system that the root of the source is on, not those
  // that are mounted below it.
  co::Co<absl::Status> Syncfs(const Header &header, fusewire::Node &node,
                              const dcfs::SyncfsRequest &request) override;

  co::Co<absl::StatusOr<std::string>> Getxattr(
      const Header &header, fusewire::Node &node,
      const dcfs::GetxattrRequest &request) override;
  co::Co<absl::StatusOr<std::string>> Listxattr(
      const Header &header, fusewire::Node &node,
      const dcfs::ListxattrRequest &request) override;
  co::Co<absl::Status> Setxattr(const Header &header, fusewire::Node &node,
                                const dcfs::SetxattrRequest &request) override;
  co::Co<absl::Status> Removexattr(
      const Header &header, fusewire::Node &node,
      const dcfs::RemovexattrRequest &request) override;

  co::Co<absl::StatusOr<fusewire::Opened>> Open(
      const Header &header, fusewire::Node &node,
      const dcfs::OpenRequest &request) override;
  co::Co<absl::StatusOr<fusewire::Created>> Create(
      const Header &header, fusewire::Node &parent,
      const dcfs::CreateRequest &request) override;
  co::Co<absl::StatusOr<fusewire::Created>> Tmpfile(
      const Header &header, fusewire::Node &parent,
      const dcfs::TmpfileRequest &request) override;
  co::Co<absl::StatusOr<size_t>> Read(const Header &header,
                                      fusewire::OpenFile &file,
                                      const dcfs::ReadRequest &request,
                                      std::span<char> out) override;
  co::Co<absl::StatusOr<uint32_t>> Write(
      const Header &header, fusewire::OpenFile &file,
      const dcfs::WriteRequest &request) override;
  co::Co<absl::StatusOr<uint64_t>> CopyFileRange(
      const Header &header, fusewire::OpenFile &from, fusewire::OpenFile &to,
      const dcfs::CopyFileRangeRequest &request) override;
  co::Co<absl::StatusOr<int64_t>> Lseek(
      const Header &header, fusewire::OpenFile &file,
      const dcfs::LseekRequest &request) override;
  // Knows no ioctl.
  co::Co<absl::StatusOr<fusewire::IoctlReply>> Ioctl(
      const Header &header, fusewire::OpenFile &file,
      const dcfs::FuseIoctlRequest &request) override;
  co::Co<absl::Status> Fallocate(
      const Header &header, fusewire::OpenFile &file,
      const dcfs::FallocateRequest &request) override;
  co::Co<absl::Status> Fsync(const Header &header, fusewire::OpenFile &file,
                             const dcfs::FsyncRequest &request) override;
  // Has nothing to do. The kernel is asked to send that of a writer all the
  // same: without it a close would not write what the program changed through a
  // mapping (dcfs::OpenReply::no_flush).
  co::Co<absl::Status> Flush(const Header &header, fusewire::OpenFile &file,
                             const dcfs::FlushRequest &request) override;
  co::Co<absl::Status> Release(
      const Header &header,
      absl_nonnull std::unique_ptr<fusewire::OpenFile> file,
      const dcfs::ReleaseRequest &request) override;

  // Never asked: Init grants neither kind of lock. The kernel keeps those that
  // programs take on this mount, and a program that uses the source directly
  // does not see them.
  co::Co<absl::StatusOr<std::optional<dcfs::FileLock>>> Getlk(
      const Header &header, fusewire::OpenFile &file,
      const dcfs::GetlkRequest &request) override;
  co::Co<absl::Status> Setlk(const Header &header, fusewire::OpenFile &file,
                             const dcfs::SetlkRequest &request) override;

  // Without Poll the kernel takes every file to be ready at all times, which a
  // regular file and a directory are. It serves every other kind itself.
  bool Polls() const override { return false; }
  co::Co<absl::StatusOr<uint32_t>> Poll(
      const Header &header, fusewire::OpenFile &file,
      const dcfs::PollRequest &request) override;

  co::Co<absl::StatusOr<fusewire::Opened>> Opendir(
      const Header &header, fusewire::Node &node,
      const dcfs::OpendirRequest &request) override;
  co::Generator<fusewire::DirEntry> Readdir(
      const Header &header, fusewire::OpenFile &file,
      const dcfs::ReaddirRequest &request) override;
  // Never asked: Init does not grant it.
  co::Generator<fusewire::DirEntryPlus> Readdirplus(
      const Header &header, fusewire::OpenFile &file,
      const dcfs::ReaddirplusRequest &request) override;
  co::Co<absl::Status> Fsyncdir(const Header &header, fusewire::OpenFile &file,
                                const dcfs::FsyncdirRequest &request) override;
  co::Co<absl::Status> Releasedir(
      const Header &header,
      absl_nonnull std::unique_ptr<fusewire::OpenFile> file,
      const dcfs::ReleasedirRequest &request) override;

 private:
  void CloseFile(absl_nonnull std::unique_ptr<fusewire::OpenFile> file);
  // What `name` leads to in `parent`, if the kernel can name that object
  // already. An entry with no node if not.
  co::Co<absl::StatusOr<fusewire::Entry>> KnownEntry(const SourceNode &parent,
                                                     std::string_view name);
  // The attributes of `name` in `parent`, or of `parent` itself without one.
  // The kernel must not keep them: the source can change without its hearing of
  // it.
  co::Co<absl::StatusOr<fusewire::StatxReply>> Attributes(
      const SourceNode &parent, std::string_view name) const;

  SourceNodes &nodes_;
  Closer &closer_;
};

}  // namespace loopback

#endif  // EXAMPLES_LOOPBACK_LOOPBACK_H_
