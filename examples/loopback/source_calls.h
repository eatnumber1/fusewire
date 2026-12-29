// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_LOOPBACK_SOURCE_CALLS_H_
#define EXAMPLES_LOOPBACK_SOURCE_CALLS_H_

// The operations on the source that a ring cannot do: io_uring has no such
// call, or it takes the caller's user and umask, or several calls in a row.
// Each may block, so a coroutine has a thread of the pool make it.

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/dirents.h"
#include "bedrock/fd.h"
#include "examples/loopback/source_nodes.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"

namespace loopback {

// The flags to open the source's file with, of those the caller gave. O_DIRECT
// goes: the buffers of the ring are not aligned. O_APPEND goes: each request
// says where it writes, and pwrite(2) on a descriptor with O_APPEND would
// append. So an append goes where the kernel believes the end is, and can
// overwrite what another writer has just appended to the source itself.
int SourceFlags(uint32_t flags);

// What `name` leads to in `parent`. The kernel asks for ".." only to use a file
// handle.
absl::StatusOr<Entry> LookUpName(SourceNodes &nodes, const SourceNode &parent,
                                 std::string_view name);
// The same without a wait, for a `parent` on a file system that has its inodes
// in memory (SourceNodes::OnLocalRoot). ENOENT is only for a name that the
// kernel remembers as missing (fs/namei.c:lookup_fast and step_into, Linux
// v6.18). After another failure LookUpName can tell: the name may not be in
// memory, or be on another mount.
absl::StatusOr<Entry> LookUpNameInMemory(SourceNodes &nodes,
                                         const SourceNode &parent,
                                         std::string_view name);

// New objects. Each belongs to the caller, or to the group of a setgid
// directory.
absl::StatusOr<Entry> MakeDirectory(SourceNodes &nodes,
                                    const dcfs::RequestHeader &caller,
                                    const SourceNode &parent,
                                    const dcfs::MkdirRequest &request);
absl::StatusOr<Entry> MakeNode(SourceNodes &nodes,
                               const dcfs::RequestHeader &caller,
                               const SourceNode &parent,
                               const dcfs::MknodRequest &request);
absl::StatusOr<Entry> MakeSymlink(SourceNodes &nodes,
                                  const dcfs::RequestHeader &caller,
                                  const SourceNode &parent,
                                  const dcfs::SymlinkRequest &request);

struct NewFile {
  Entry entry;
  bedrock::FileDescriptor file;
};
absl::StatusOr<NewFile> CreateFile(SourceNodes &nodes,
                                   const dcfs::RequestHeader &caller,
                                   const SourceNode &parent,
                                   const dcfs::CreateRequest &request);
// One without a name.
absl::StatusOr<NewFile> CreateFile(SourceNodes &nodes,
                                   const dcfs::RequestHeader &caller,
                                   const SourceNode &parent,
                                   const dcfs::TmpfileRequest &request);

// `mode` without the bits that a change of the contents takes away: setuid, and
// setgid where the group may execute. Without that, setgid once meant mandatory
// locks (inode(7)).
constexpr mode_t WithoutSetids(mode_t mode) {
  if (!S_ISREG(mode)) return mode;
  mode_t gone = S_ISUID | ((mode & S_IXGRP) != 0 ? S_ISGID : mode_t{0});
  return mode & ~gone;
}

// Makes the changes, and gives the attributes after them.
absl::StatusOr<struct stat> ChangeAttributes(
    const SourceNode &node, const dcfs::SetattrRequest &request);
// These put what they read into `out` and give its size, as the system calls.
absl::StatusOr<size_t> ReadLink(const SourceNode &node, std::span<char> out);
absl::StatusOr<struct statvfs> StatFileSystem(const SourceNode &node);
// Makes durable all of the file system that the directory `node` is on.
absl::Status SyncFileSystem(const SourceNode &node);

absl::StatusOr<size_t> GetXattr(const SourceNode &node, std::string_view name,
                                std::span<char> out);
absl::StatusOr<size_t> ListXattrs(const SourceNode &node, std::span<char> out);
absl::Status SetXattr(const SourceNode &node,
                      const dcfs::SetxattrRequest &request);
absl::Status RemoveXattr(const SourceNode &node, std::string_view name);

absl::StatusOr<uint64_t> CopyRange(const bedrock::FileDescriptor &from,
                                   const bedrock::FileDescriptor &to,
                                   const dcfs::CopyFileRangeRequest &request);
absl::StatusOr<int64_t> Seek(const bedrock::FileDescriptor &file,
                             const dcfs::LseekRequest &request);
absl::Status Allocate(const bedrock::FileDescriptor &file,
                      const dcfs::FallocateRequest &request);

// Entries of a directory, with the bytes that their names are in.
struct Listing {
  std::vector<char> records;
  std::vector<bedrock::Dirent> entries;
};
// Those from `offset` (0 or an earlier entry's `next`) on, as many as
// getdents64(2) puts into `size` bytes. None at the end.
absl::StatusOr<Listing> ListDirectory(const bedrock::FileDescriptor &directory,
                                      uint64_t offset, size_t size);

}  // namespace loopback

#endif  // EXAMPLES_LOOPBACK_SOURCE_CALLS_H_
