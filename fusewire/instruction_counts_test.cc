// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How many instructions fusewire takes for a request: from where the slot gets
// the kernel's answer from the ring, to the command that gives the slot back
// with the reply. The kernel's own, those of the file system and those of the
// loop around the ring are not in it, but those of the slot's owner here
// (testonly/serving_slot.h) are. No proof tried: it is callgrind that counts.
#include "bedrock/testonly/instruction_counts.h"

#include <fcntl.h>
#include <linux/fuse.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/time/time.h"
#include "bedrock/cpu_set.h"
#include "bedrock/fd.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/file_system.h"
#include "fusewire/file_system_server.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/node_ref.h"
#include "fusewire/testonly/fake_queue.h"
#include "fusewire/testonly/serving_slot.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/status_macros.h"

namespace fusewire {
namespace {

using ::absl_testing::IsOk;

// How often a counted request comes.
constexpr uint64_t kTimes = 100;
// chosen: as many entries of a directory as a request reads in one turn
// (co::Turns). What it does after that is under no call of Finish.
constexpr uint64_t kNames = 50;
constexpr uint64_t kNode = 5;
// The first of the nodes that creates give.
constexpr uint64_t kFirstNew = 1000;
constexpr size_t kPage = 4096;
constexpr size_t kPayloadSize = 16 * kPage;

struct StillNode {};
struct StillFile {};

// Has every answer ready but that of Statfs, and does nothing.
class Still final {
 public:
  using Node = StillNode;
  using OpenFile = StillFile;

  Still() {
    for (uint64_t i = 0; i < kNames; ++i) {
      names_.push_back(absl::StrCat("n", i));
    }
  }

  co::Co<absl::StatusOr<Entry<Node>>> Lookup(const Header &, Node &,
                                             const dcfs::LookupRequest &) {
    co_return Give(kNode);
  }
  co::Co<absl::StatusOr<AttrReply>> Getattr(const Header &, Node &,
                                            OpenFile *absl_nullable,
                                            const dcfs::GetattrRequest &) {
    co_return AttrReply{.attr = attr_, .timeout = absl::Seconds(1)};
  }
  co::Co<absl::StatusOr<AttrReply>> Setattr(const Header &, Node &,
                                            OpenFile *absl_nullable,
                                            const dcfs::SetattrRequest &) {
    co_return AttrReply{.attr = attr_, .timeout = absl::Seconds(1)};
  }
  static co::Co<absl::StatusOr<Opened<OpenFile>>> Open(
      const Header &, Node &, const dcfs::OpenRequest &) {
    co_return Opened<OpenFile>{.file = std::make_unique<OpenFile>()};
  }
  static co::Co<absl::StatusOr<Opened<OpenFile>>> Opendir(
      const Header &, Node &, const dcfs::OpendirRequest &) {
    co_return Opened<OpenFile>{.file = std::make_unique<OpenFile>()};
  }
  co::Co<absl::StatusOr<Created<Node, OpenFile>>> Create(
      const Header &, Node &, const dcfs::CreateRequest &) {
    co_return Created<Node, OpenFile>{
        .entry = Give(next_new_++),
        .open = {.file = std::make_unique<OpenFile>()}};
  }
  static co::Co<absl::Status> Unlink(const Header &, Node &,
                                     const dcfs::UnlinkRequest &) {
    co_return absl::OkStatus();
  }
  static co::Co<absl::Status> Rename(const Header &, Node &, Node &,
                                     const dcfs::RenameRequest &) {
    co_return absl::OkStatus();
  }
  static co::Co<absl::StatusOr<size_t>> Read(const Header &, OpenFile &,
                                             const dcfs::ReadRequest &,
                                             std::span<char>) {
    co_return kPage;
  }
  static co::Co<absl::StatusOr<uint32_t>> Write(const Header &, OpenFile &,
                                                const dcfs::WriteRequest &) {
    co_return uint32_t{kPage};
  }
  static co::Co<absl::Status> Release(const Header &,
                                      absl_nonnull std::unique_ptr<OpenFile>,
                                      const dcfs::ReleaseRequest &) {
    co_return absl::OkStatus();
  }
  co::Generator<DirEntry> Readdir(const Header &, OpenFile &,
                                  const dcfs::ReaddirRequest &) {
    for (uint64_t i = 0; i < names_.size(); ++i) {
      co_yield DirEntry{.name = names_[i],
                        .ino = kNode,
                        .mode = S_IFREG,
                        .next_offset = i + 1};
    }
    co_return absl::OkStatus();
  }
  co::Generator<DirEntryPlus<Node>> Readdirplus(
      const Header &, OpenFile &, const dcfs::ReaddirplusRequest &) {
    for (uint64_t i = 0; i < names_.size(); ++i) {
      co_yield DirEntryPlus<Node>{
          .name = names_[i], .entry = Give(kNode + i), .next_offset = i + 1};
    }
    co_return absl::OkStatus();
  }
  // Waits for Answer.
  co::Co<absl::StatusOr<struct statvfs>> Statfs(const Header &, Node &,
                                                const dcfs::StatfsRequest &) {
    CO_RETURN_IF_ERROR(co_await answer_.Wait());
    struct statvfs nothing = {};
    co_return nothing;
  }
  void Answer() { answer_.Set(); }

 private:
  static struct stat Attr() {
    struct stat attr = {};
    attr.st_mode = S_IFREG;
    return attr;
  }
  Entry<Node> Give(uint64_t id) {
    return {.id = id,
            .node = Borrowed(node_),
            .attr = attr_,
            .entry_timeout = absl::Seconds(1),
            .attr_timeout = absl::Seconds(1)};
  }

  const struct stat attr_ = Attr();
  Node node_;
  uint64_t next_new_ = kFirstNew;
  std::vector<std::string> names_;
  co::Event answer_;
};

// What the kernel sends of a name, and of two.
constexpr std::string_view kName("n\0", 2);
constexpr std::string_view kTwoNames("n\0m\0", 4);

// A server of Still, with a node and an open file that requests can be about.
class Served {
 public:
  explicit Served(const bedrock::FileDescriptor &device)
      : serving_(queue_, device, 0, kPayloadSize, server_) {}

  void Send(uint32_t opcode, std::string_view op_header,
            std::string_view payload, uint64_t node = kNode) {
    queue_.Send(opcode, /*unique=*/1, op_header, payload, node);
    // Without a reply yet it is the request's opcode.
    CHECK_EQ(queue_.reply_header().error, 0) << opcode;
  }
  // The same with the header `in`. It takes no memory from the heap, which
  // would count as the request's.
  template <typename In>
  void SendIn(uint32_t opcode, const In &in, std::string_view payload) {
    auto bytes = std::bit_cast<std::array<char, sizeof(In)>>(in);
    Send(opcode, {bytes.data(), bytes.size()}, payload);
  }
  // A request that waits in the file system, until Answer.
  void SendWaiting() { queue_.Send(FUSE_STATFS, /*unique=*/1, "", "", kNode); }
  void Answer() {
    files_.Answer();
    queue_.inbox().FinishAnswered();
    serving_.Answer();
    CHECK_EQ(queue_.reply_header().error, 0);
  }
  // Opens a file, and returns its number.
  uint64_t Open() {
    SendIn(FUSE_OPEN, fuse_open_in{}, "");
    std::array<char, sizeof(fuse_open_out)> opened = {};
    std::ranges::copy(queue_.reply().substr(0, opened.size()), opened.begin());
    return std::bit_cast<fuse_open_out>(opened).fh;
  }
  uint64_t file() const { return file_; }
  // Opens the files that TakeOpened gives.
  void OpenMany() {
    for (uint64_t i = 0; i < kTimes; ++i) opened_.push_back(Open());
  }
  uint64_t TakeOpened() {
    uint64_t file = opened_.back();
    opened_.pop_back();
    return file;
  }

 private:
  // Has the server know the node, and returns the number of the open file.
  uint64_t Begin() {
    serving_.Start();
    Send(FUSE_LOOKUP, "", kName, FUSE_ROOT_ID);
    return Open();
  }

  FakeQueue queue_;
  Still files_;
  StillNode root_;
  FileSystemServer<Still> server_{files_, root_};
  ServingSlot serving_;
  const uint64_t file_ = Begin();
  std::vector<uint64_t> opened_;
};

// A read or write of a page, or of a directory.
template <typename T>
T AboutData(uint64_t file, uint32_t size) {
  T in = {};
  in.fh = file;
  in.size = size;
  return in;
}

// Sends one of the requests of each operation.
using SendOne = absl::AnyInvocable<void(Served &) const>;

absl::btree_map<std::string_view, SendOne> Requests() {
  absl::btree_map<std::string_view, SendOne> requests;
  requests.emplace("lookup",
                   [](Served &it) { it.Send(FUSE_LOOKUP, "", kName); });
  requests.emplace("getattr", [](Served &it) {
    it.SendIn(FUSE_GETATTR, fuse_getattr_in{}, "");
  });
  requests.emplace("setattr", [](Served &it) {
    it.SendIn(FUSE_SETATTR, fuse_setattr_in{}, "");
  });
  requests.emplace("open", [](Served &it) { it.Open(); });
  requests.emplace("read", [](Served &it) {
    it.SendIn(FUSE_READ, AboutData<fuse_read_in>(it.file(), kPage), "");
  });
  requests.emplace("write", [page = std::string(kPage, 'x')](Served &it) {
    it.SendIn(FUSE_WRITE, AboutData<fuse_write_in>(it.file(), kPage), page);
  });
  requests.emplace("release", [](Served &it) {
    fuse_release_in in = {};
    in.fh = it.TakeOpened();
    it.SendIn(FUSE_RELEASE, in, "");
  });
  requests.emplace("create", [](Served &it) {
    it.SendIn(FUSE_CREATE, fuse_create_in{}, kName);
  });
  requests.emplace("unlink",
                   [](Served &it) { it.Send(FUSE_UNLINK, "", kName); });
  requests.emplace("rename", [](Served &it) {
    fuse_rename2_in in = {};
    in.newdir = kNode;
    it.SendIn(FUSE_RENAME2, in, kTwoNames);
  });
  requests.emplace("readdir50", [](Served &it) {
    it.SendIn(FUSE_READDIR, AboutData<fuse_read_in>(it.file(), kPayloadSize),
              "");
  });
  requests.emplace("readdirplus50", [](Served &it) {
    it.SendIn(FUSE_READDIRPLUS,
              AboutData<fuse_read_in>(it.file(), kPayloadSize), "");
  });
  return requests;
}

// What a request holds while it waits in the file system, besides its slot.
void CountWaiting(std::string_view operation,
                  const bedrock::FileDescriptor &device) {
  std::vector<std::unique_ptr<Served>> servers;
  servers.reserve(kTimes);
  for (uint64_t i = 0; i < kTimes; ++i) {
    servers.push_back(std::make_unique<Served>(device));
  }
  bedrock::CountHeld(operation, [&] {
    for (const auto &server : servers) server->SendWaiting();
  });
  for (const auto &server : servers) server->Answer();
}

TEST(InstructionCountsTest, EachRequestHasItsNumber) {
  constexpr std::array<std::string_view, 13> kOperations = {
      "lookup",    "getattr",       "setattr", "open",   "read",
      "write",     "release",       "create",  "unlink", "rename",
      "readdir50", "readdirplus50", "waiting"};
  constexpr std::array<std::string_view, 1> kHeld = {"waiting"};
  // The other side of the slot, which calls fusewire's code again.
  constexpr std::array<std::string_view, 2> kNotFusewire = {
      "fusewire::(anonymous namespace)::Still::", "fusewire::FakeQueue::"};
  bedrock::ExpectPinnedInstructions(
      {.names = kOperations,
       .code = {.loop_entry = "co::Operation::Finish(",
                .test_only = kNotFusewire,
                .trampolines = kNotFusewire,
                .hooks = {}},
       .held = kHeld},
      [](std::string_view operation) {
        // KernelHolds has a table for each CPU. A move to another one would
        // count the growth of one more.
        ASSERT_THAT(
            bedrock::syscalls::sched_setaffinity(
                0, bedrock::CpuSetOf(bedrock::syscalls::sched_getcpu())),
            IsOk());
        // Any file: nothing reads it.
        std::string path = ::testing::TempDir() + "/device.XXXXXX";
        ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                             bedrock::syscalls::mkstemp(path));
        if (operation == "waiting") {
          CountWaiting(operation, device);
          return;
        }
        Served served(device);
        if (operation == "release") served.OpenMany();
        absl::btree_map<std::string_view, SendOne> requests = Requests();
        const SendOne &send = requests.at(operation);
        bedrock::CountInstructions(operation, [&] {
          for (uint64_t i = 0; i < kTimes; ++i) send(served);
        });
      });
}

}  // namespace
}  // namespace fusewire
