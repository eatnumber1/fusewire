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
#include <string>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "bedrock/status.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "fusewire/kernel_holds.h"
#include "ringwork/co.h"

namespace hello {
namespace {

using ::fusewire::AttrReply;
using ::fusewire::DirEntry;
using ::fusewire::Entry;
using ::fusewire::Opened;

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

// A file or directory of this file system.
struct HelloNode final : fusewire::Node {
  explicit HelloNode(const struct stat &st) : attr(st) {}
  const struct stat attr;
};

// A file or directory that a program has open.
struct HelloFile final : fusewire::OpenFile {
  explicit HelloFile(std::string_view data) : text(data) {}
  const std::string text;
};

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

// The server hands back the nodes that this file system gave it.
const struct stat &AttrOf(const fusewire::Node &node) {
  return dynamic_cast<const HelloNode &>(node).attr;
}

}  // namespace

Hello::Hello()
    : root_(std::make_shared<HelloNode>(RootAttr())),
      greeting_(std::make_shared<HelloNode>(GreetingAttr())) {}

absl::StatusOr<dcfs::InitChoice> Hello::Init(const dcfs::InitOffer &offer) {
  return dcfs::InitChoice{.grants = dcfs::InitGrants(offer),
                          .limits = {.max_readahead = offer.max_readahead}};
}

co::Co<absl::StatusOr<Entry>> Hello::Lookup(
    const Header & /*header*/, fusewire::Node & /*parent*/,
    const dcfs::LookupRequest &request) {
  if (request.name != kName) {
    co_return bedrock::ErrnoToStatus(ENOENT, request.name);
  }
  co_return Entry{.id = kGreetingId,
                  .node = greeting_,
                  .attr = AttrOf(*greeting_),
                  .entry_timeout = kKept,
                  .attr_timeout = kKept};
}

co::Co<absl::StatusOr<AttrReply>> Hello::Getattr(
    const Header & /*header*/, fusewire::Node &node,
    fusewire::OpenFile *absl_nullable /*file*/,
    const dcfs::GetattrRequest & /*request*/) {
  co_return AttrReply{.attr = AttrOf(node), .timeout = kKept};
}

co::Co<absl::StatusOr<Opened>> Hello::Open(
    const Header & /*header*/, fusewire::Node & /*node*/,
    const dcfs::OpenRequest & /*request*/) {
  co_return Opened{.file = std::make_unique<HelloFile>(kText)};
}

co::Co<absl::StatusOr<size_t>> Hello::Read(const Header & /*header*/,
                                           fusewire::OpenFile &file,
                                           const dcfs::ReadRequest &request,
                                           std::span<char> out) {
  std::string_view text = dynamic_cast<const HelloFile &>(file).text;
  text.remove_prefix(std::min<size_t>(request.offset, text.size()));
  co_return text.copy(out.data(), out.size());
}

co::Co<absl::StatusOr<Opened>> Hello::Opendir(
    const Header & /*header*/, fusewire::Node & /*node*/,
    const dcfs::OpendirRequest & /*request*/) {
  co_return Opened{.file = std::make_unique<HelloFile>("")};
}

co::Generator<DirEntry> Hello::Readdir(const Header & /*header*/,
                                       fusewire::OpenFile & /*file*/,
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
