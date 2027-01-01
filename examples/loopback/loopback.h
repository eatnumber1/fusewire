// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_LOOPBACK_LOOPBACK_H_
#define EXAMPLES_LOOPBACK_LOOPBACK_H_

// A file system that serves an existing directory and passes every operation
// on to it. It keeps no data and no attributes, so each answer is the served
// directory's own at that moment. It is the example of a file system on this
// library: to write another, replace the methods and keep serve.cc.

#include <fcntl.h>
#include <sys/statvfs.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/types/optional_ref.h"
#include "bedrock/syscalls.h"
#include "examples/loopback/closer.h"
#include "examples/loopback/source_nodes.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "fusewire/transfer.h"
#include "ringwork/co.h"

namespace loopback {

// A file or directory of the source that a program has open.
class SourceFile final {
 public:
  // `flags`: those of the open. `local`: SourceNodes::OnLocalRoot of its node.
  SourceFile(bedrock::FileDescriptor fd, uint32_t flags, bool local)
      : fd_(std::move(fd)),
        only_reads_((flags & O_ACCMODE) == O_RDONLY),
        local_(local) {}

  const bedrock::FileDescriptor &fd() const { return fd_; }
  bedrock::FileDescriptor TakeFd() { return std::move(fd_); }
  bool only_reads() const { return only_reads_; }
  bool local() const { return local_; }

 private:
  bedrock::FileDescriptor fd_;
  bool only_reads_;
  bool local_;
};

using Opened = fusewire::Opened<SourceFile>;
using Created = fusewire::Created<SourceNode, SourceFile>;

// What a method can ask the ring for it awaits there, and the rest runs on the
// pool in one piece. As on the source's own file system, a signal does not end
// an operation early: each is shielded.
class Loopback final {
 public:
  using Node = SourceNode;
  using OpenFile = SourceFile;
  using Header = fusewire::Header;

  // Serves the root of `nodes`. With `passthrough`, the FUSE device, the kernel
  // reads and writes the files itself where it can. All outlive this.
  Loopback(SourceNodes &nodes, Closer &closer,
           absl::optional_ref<const bedrock::FileDescriptor> passthrough)
      : nodes_(nodes), closer_(closer), passthrough_(passthrough) {}

  // What to answer the kernel's INIT with.
  absl::StatusOr<dcfs::InitChoice> Init(const dcfs::InitOffer &offer) const;

  co::Co<absl::StatusOr<Entry>> Lookup(const Header &header, SourceNode &parent,
                                       const dcfs::LookupRequest &request);
  co::Co<absl::StatusOr<Entry>> LookupId(const Header &header, uint64_t id);
  co::Co<absl::StatusOr<Entry>> Mknod(const Header &header, SourceNode &parent,
                                      const dcfs::MknodRequest &request);
  co::Co<absl::StatusOr<Entry>> Mkdir(const Header &header, SourceNode &parent,
                                      const dcfs::MkdirRequest &request);
  co::Co<absl::StatusOr<Entry>> Symlink(const Header &header,
                                        SourceNode &parent,
                                        const dcfs::SymlinkRequest &request);
  co::Co<absl::StatusOr<Entry>> Link(const Header &header, SourceNode &node,
                                     SourceNode &parent,
                                     const dcfs::LinkRequest &request);
  static co::Co<absl::Status> Unlink(const Header &header, SourceNode &parent,
                                     const dcfs::UnlinkRequest &request);
  static co::Co<absl::Status> Rmdir(const Header &header, SourceNode &parent,
                                    const dcfs::RmdirRequest &request);
  static co::Co<absl::Status> Rename(const Header &header,
                                     SourceNode &old_parent,
                                     SourceNode &new_parent,
                                     const dcfs::RenameRequest &request);

  co::Co<absl::StatusOr<fusewire::AttrReply>> Getattr(
      const Header &header, SourceNode &node, SourceFile *absl_nullable file,
      const dcfs::GetattrRequest &request);
  co::Co<absl::StatusOr<fusewire::StatxReply>> Statx(
      const Header &header, SourceNode &node, SourceFile *absl_nullable file,
      const dcfs::StatxRequest &request);
  static co::Co<absl::StatusOr<fusewire::AttrReply>> Setattr(
      const Header &header, SourceNode &node, SourceFile *absl_nullable file,
      const dcfs::SetattrRequest &request);
  static co::Co<absl::StatusOr<size_t>> Readlink(
      const Header &header, SourceNode &node,
      const dcfs::ReadlinkRequest &request, std::span<char> out);
  static co::Co<absl::StatusOr<struct statvfs>> Statfs(
      const Header &header, SourceNode &node,
      const dcfs::StatfsRequest &request);
  // Synchronizes the file system that the root of the source is on, not those
  // that are mounted below it.
  static co::Co<absl::Status> Syncfs(const Header &header, SourceNode &node,
                                     const dcfs::SyncfsRequest &request);

  static co::Co<absl::StatusOr<size_t>> Getxattr(
      const Header &header, SourceNode &node,
      const dcfs::GetxattrRequest &request, std::span<char> out);
  static co::Co<absl::StatusOr<size_t>> Listxattr(
      const Header &header, SourceNode &node,
      const dcfs::ListxattrRequest &request, std::span<char> out);
  static co::Co<absl::Status> Setxattr(const Header &header, SourceNode &node,
                                       const dcfs::SetxattrRequest &request);
  static co::Co<absl::Status> Removexattr(
      const Header &header, SourceNode &node,
      const dcfs::RemovexattrRequest &request);

  co::Co<absl::StatusOr<Opened>> Open(const Header &header, SourceNode &node,
                                      const dcfs::OpenRequest &request);
  co::Co<absl::StatusOr<Created>> Create(const Header &header,
                                         SourceNode &parent,
                                         const dcfs::CreateRequest &request);
  co::Co<absl::StatusOr<Created>> Tmpfile(const Header &header,
                                          SourceNode &parent,
                                          const dcfs::TmpfileRequest &request);
  static co::Co<absl::StatusOr<size_t>> Read(const Header &header,
                                             SourceFile &file,
                                             const dcfs::ReadRequest &request,
                                             fusewire::ReadTransfer out);
  static co::Co<absl::StatusOr<uint32_t>> Write(
      const Header &header, SourceFile &file, const dcfs::WriteRequest &request,
      fusewire::WriteTransfer data);
  static co::Co<absl::StatusOr<uint64_t>> CopyFileRange(
      const Header &header, SourceFile &from, SourceFile &to,
      const dcfs::CopyFileRangeRequest &request);
  static co::Co<absl::StatusOr<int64_t>> Lseek(
      const Header &header, SourceFile &file,
      const dcfs::LseekRequest &request);
  static co::Co<absl::Status> Fallocate(const Header &header, SourceFile &file,
                                        const dcfs::FallocateRequest &request);
  static co::Co<absl::Status> Fsync(const Header &header, SourceFile &file,
                                    const dcfs::FsyncRequest &request);
  // Closes a copy of the source's descriptor, so that a failed close of the
  // source reaches the program. FLUSH comes at a close(2) also while a dup, a
  // fork or a mapping still has the file (fs/open.c:filp_flush, Linux v6.18),
  // but not at every one (file_system.h, HasFlush); RELEASE closes the file's
  // own descriptor.
  static co::Co<absl::Status> Flush(const Header &header, SourceFile &file,
                                    const dcfs::FlushRequest &request);
  co::Co<absl::Status> Release(const Header &header,
                               absl_nonnull std::unique_ptr<SourceFile> file,
                               const dcfs::ReleaseRequest &request);

  co::Co<absl::StatusOr<Opened>> Opendir(const Header &header, SourceNode &node,
                                         const dcfs::OpendirRequest &request);
  static co::Generator<fusewire::DirEntry> Readdir(
      const Header &header, SourceFile &file,
      const dcfs::ReaddirRequest &request);
  static co::Co<absl::Status> Fsyncdir(const Header &header, SourceFile &file,
                                       const dcfs::FsyncdirRequest &request);
  co::Co<absl::Status> Releasedir(const Header &header,
                                  absl_nonnull std::unique_ptr<SourceFile> file,
                                  const dcfs::ReleasedirRequest &request);

 private:
  void CloseFile(absl_nonnull std::unique_ptr<SourceFile> file);
  // The kernel must not keep them: the source can change without its hearing of
  // it.
  [[clang::coro_wrapper]] co::Co<absl::StatusOr<struct statx>> Attributes(
      const SourceNode &node) const;

  SourceNodes &nodes_;
  Closer &closer_;
  absl::optional_ref<const bedrock::FileDescriptor> passthrough_;
};

// Without locks: the kernel keeps those that programs take on this mount, and a
// program that uses the source directly does not see them. Without Poll: the
// kernel takes every file to be ready at all times, which a regular file and a
// directory are, and serves every other kind itself.
static_assert(fusewire::ServesOnly<Loopback>(
    {"Lookup",   "LookupId",  "Mknod",        "Mkdir",         "Symlink",
     "Link",     "Unlink",    "Rmdir",        "Rename",        "Getattr",
     "Statx",    "Setattr",   "Readlink",     "Statfs",        "Syncfs",
     "Getxattr", "Listxattr", "Setxattr",     "Removexattr",   "Open",
     "Create",   "Tmpfile",   "ReadTransfer", "WriteTransfer", "CopyFileRange",
     "Lseek",    "Fallocate", "Fsync",        "Flush",         "Release",
     "Opendir",  "Readdir",   "Fsyncdir",     "Releasedir"}));

}  // namespace loopback

#endif  // EXAMPLES_LOOPBACK_LOOPBACK_H_
