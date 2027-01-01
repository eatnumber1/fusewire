// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "examples/hello/hello.h"

#include <linux/fuse.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "bedrock/status.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "fusewire/node_ref.h"
#include "ringwork/co.h"

namespace hello {
namespace {

using ::fusewire::AttrReply;
using ::fusewire::DirEntry;

constexpr std::string_view kName = "greeting";
constexpr std::string_view kText = "Hello, world!\n";
// The nodes' numbers. The kernel gives the root its own.
constexpr uint64_t kRootId = FUSE_ROOT_ID;
constexpr uint64_t kGreetingId = kRootId + 1;
// Everyone may read, and nobody may write.
constexpr mode_t kReadable = 0444;
// The same for a directory, where a name is found by the right to execute it.
constexpr mode_t kSearchable = 0555;
// chosen: long, because nothing here ever changes.
constexpr absl::Duration kKept = absl::Hours(1);

struct stat RootAttr() {
  struct stat st = {};
  st.st_ino = kRootId;
  st.st_mode = S_IFDIR | kSearchable;
  st.st_nlink = 2;
  return st;
}

struct stat GreetingAttr() {
  struct stat st = {};
  st.st_ino = kGreetingId;
  st.st_mode = S_IFREG | kReadable;
  st.st_nlink = 1;
  st.st_size = static_cast<off_t>(kText.size());
  return st;
}

}  // namespace

Hello::Hello() : root_(RootAttr()), greeting_(GreetingAttr()) {}

absl::StatusOr<dcfs::InitChoice> Hello::Init(const dcfs::InitOffer &offer) {
  dcfs::InitGrants grants(offer);
  grants.Grant(dcfs::InitFlag::kParallelDirops);
  return dcfs::InitChoice{.grants = grants,
                          .limits = {.max_readahead = offer.max_readahead}};
}

co::Co<absl::StatusOr<Entry>> Hello::Lookup(
    const Header & /*header*/, HelloNode & /*parent*/,
    const dcfs::LookupRequest &request) {
  if (request.name != kName) {
    co_return bedrock::ErrnoToStatus(ENOENT, request.name);
  }
  co_return Entry{.id = kGreetingId,
                  .node = fusewire::Borrowed(greeting_),
                  .attr = greeting_.attr,
                  .entry_timeout = kKept,
                  .attr_timeout = kKept};
}

co::Co<absl::StatusOr<AttrReply>> Hello::Getattr(
    const Header & /*header*/, HelloNode &node,
    HelloFile *absl_nullable /*file*/,
    const dcfs::GetattrRequest & /*request*/) {
  co_return AttrReply{.attr = node.attr, .timeout = kKept};
}

co::Co<absl::StatusOr<Opened>> Hello::Open(
    const Header & /*header*/, HelloNode & /*node*/,
    const dcfs::OpenRequest & /*request*/) {
  co_return Opened{.file = std::make_unique<HelloFile>(kText)};
}

co::Co<absl::StatusOr<size_t>> Hello::Read(const Header & /*header*/,
                                           HelloFile &file,
                                           const dcfs::ReadRequest &request,
                                           std::span<char> out) {
  std::string_view text = file.text;
  text.remove_prefix(std::min<size_t>(request.offset, text.size()));
  co_return text.copy(out.data(), out.size());
}

co::Co<absl::StatusOr<Opened>> Hello::Opendir(
    const Header & /*header*/, HelloNode & /*node*/,
    const dcfs::OpendirRequest & /*request*/) {
  co_return Opened{.file = std::make_unique<HelloFile>("")};
}

co::Generator<DirEntry> Hello::Readdir(const Header & /*header*/,
                                       HelloFile & /*file*/,
                                       const dcfs::ReaddirRequest &request) {
  // Each next_offset is the number of entries up to it.
  constexpr std::array<DirEntry, 3> kEntries = {{
      {.name = ".", .ino = kRootId, .mode = S_IFDIR, .next_offset = 1},
      {.name = "..", .ino = kRootId, .mode = S_IFDIR, .next_offset = 2},
      {.name = kName, .ino = kGreetingId, .mode = S_IFREG, .next_offset = 3},
  }};
  for (const DirEntry &entry : kEntries) {
    if (entry.next_offset > request.offset) co_yield entry;
  }
  co_return absl::OkStatus();
}

}  // namespace hello
