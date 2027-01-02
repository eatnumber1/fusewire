// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What fusewire has two requests share that two CPUs answer at once: for two
// files nothing, and for one file what shared_memory.txt says. The file system
// here shares nothing itself. The kernel's part, and that of the loop around
// the ring, are not in it. No proof tried: bedrock's prover can't say yet that
// a function uses no other memory.
#include "bedrock/testonly/shared_memory.h"

#include <fcntl.h>
#include <linux/fuse.h>
#include <sched.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/cpu_set.h"
#include "bedrock/fd.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/file_system.h"
#include "fusewire/file_system_server.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/node_ref.h"
#include "fusewire/ring_slot.h"
#include "fusewire/testonly/fake_queue.h"
#include "fusewire/testonly/serving_slot.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"

namespace fusewire {
namespace {

// The file of the first thread. The second's is the next, if it has another.
constexpr uint64_t kFile = 10;
constexpr uint64_t kNames = 50;
constexpr uint32_t kPage = 4096;
constexpr uint32_t kPayloadSize = 16 * kPage;

struct Numbered {
  uint64_t id = 0;
};
struct OpenNumbered {
  uint64_t id = 0;
};

// Answers from the request alone, and with the same node each time.
class Stateless final {
 public:
  using Node = Numbered;
  using OpenFile = OpenNumbered;

  // A file's name is its number, of two digits.
  co::Co<absl::StatusOr<Entry<Node>>> Lookup(
      const Header &, Node &, const dcfs::LookupRequest &request) {
    constexpr uint64_t kTen = 10;
    uint64_t id = 0;
    for (char digit : request.name) {
      id = (id * kTen) + static_cast<uint64_t>(digit - '0');
    }
    struct stat attr = {};
    attr.st_mode = S_IFREG;
    co_return Entry<Node>{.id = id,
                          .node = nodes_.at(id - kFile),
                          .attr = attr,
                          .entry_timeout = {},
                          .attr_timeout = {}};
  }
  static co::Co<absl::StatusOr<AttrReply>> Getattr(
      const Header &, Node &node, OpenFile *absl_nullable,
      const dcfs::GetattrRequest &) {
    AttrReply reply;
    reply.attr.st_ino = node.id;
    co_return reply;
  }
  static co::Co<absl::StatusOr<size_t>> Readlink(const Header &, Node &,
                                                 const dcfs::ReadlinkRequest &,
                                                 std::span<char> out) {
    out.front() = 'x';
    co_return 1;
  }
  static co::Co<absl::StatusOr<Opened<OpenFile>>> Open(
      const Header &, Node &node, const dcfs::OpenRequest &) {
    co_return Opened<OpenFile>{.file = std::make_unique<OpenFile>(node.id)};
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
  static co::Co<absl::StatusOr<Opened<OpenFile>>> Opendir(
      const Header &, Node &node, const dcfs::OpendirRequest &) {
    co_return Opened<OpenFile>{.file = std::make_unique<OpenFile>(node.id)};
  }
  static co::Generator<DirEntry> Readdir(const Header &, OpenFile &,
                                         const dcfs::ReaddirRequest &) {
    for (uint64_t i = 0; i < kNames; ++i) {
      co_yield DirEntry{
          .name = "name", .ino = 1, .mode = S_IFREG, .next_offset = i + 1};
    }
    co_return absl::OkStatus();
  }

 private:
  const std::array<absl_nonnull NodeRef<Node>, 2> nodes_ = {
      MakeNode<Node>(kFile), MakeNode<Node>(kFile + 1)};
};

// About the open file `file`.
template <typename In>
In About(uint64_t file, uint32_t size) {
  In in = {};
  in.fh = file;
  in.size = size;
  return in;
}

// One thread's slot of the server, with a file that it knows and has open.
class Asker {
 public:
  Asker(const bedrock::FileDescriptor &device, uint16_t queue,
        SlotServer &server, uint64_t file)
      : name_(absl::StrCat(file, std::string_view("\0", 1))),
        file_(file),
        serving_(queue_, device, queue, kPayloadSize, server) {}

  // Sends the request with that name.
  void Ask(std::string_view request) {
    if (request == "lookup") {
      Lookup();
    } else if (request == "getattr") {
      SendIn(FUSE_GETATTR, fuse_getattr_in{});
    } else if (request == "readlink") {
      Send(FUSE_READLINK, "", "", file_);
    } else if (request == "read") {
      SendIn(FUSE_READ, About<fuse_read_in>(opened_, kPage));
    } else if (request == "write") {
      SendIn(FUSE_WRITE, About<fuse_write_in>(opened_, kPage), page_);
    } else if (request == "readdir") {
      SendIn(FUSE_READDIR, About<fuse_read_in>(directory_, kPayloadSize));
    } else {
      CHECK_EQ(request, "open");
      fuse_release_in in = {};
      in.fh = Open(FUSE_OPEN);
      SendIn(FUSE_RELEASE, in);
    }
  }

 private:
  void Send(uint32_t opcode, std::string_view op_header,
            std::string_view payload, uint64_t node) {
    queue_.Send(opcode, /*unique=*/1, op_header, payload, node);
    // Without a reply yet it is the request's opcode.
    CHECK_EQ(queue_.reply_header().error, 0) << opcode;
  }
  template <typename In>
  void SendIn(uint32_t opcode, const In &in, std::string_view payload = "") {
    auto bytes = std::bit_cast<std::array<char, sizeof(In)>>(in);
    Send(opcode, {bytes.data(), bytes.size()}, payload, file_);
  }
  // Has the server know the file, and opens it.
  uint64_t Begin() {
    serving_.Start();
    Lookup();
    return Open(FUSE_OPEN);
  }
  void Lookup() { Send(FUSE_LOOKUP, "", name_, FUSE_ROOT_ID); }
  // Returns the number of the open file.
  uint64_t Open(uint32_t opcode) {
    SendIn(opcode, fuse_open_in{});
    std::array<char, sizeof(fuse_open_out)> opened = {};
    std::ranges::copy(queue_.reply().substr(0, opened.size()), opened.begin());
    return std::bit_cast<fuse_open_out>(opened).fh;
  }

  const std::string page_ = std::string(kPage, 'x');
  const std::string name_;
  const uint64_t file_;
  FakeQueue queue_;
  ServingSlot serving_;
  const uint64_t opened_ = Begin();
  const uint64_t directory_ = Open(FUSE_OPENDIR);
};

// The CPUs that this may run on.
std::vector<int> Cpus() {
  absl::StatusOr<cpu_set_t> allowed = bedrock::syscalls::sched_getaffinity(0);
  CHECK_OK(allowed);
  std::vector<int> cpus;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (bedrock::HaveACpuInCommon(*allowed, bedrock::CpuSetOf(cpu))) {
      cpus.push_back(cpu);
    }
  }
  return cpus;
}

// What the two threads use together.
struct Served {
  Stateless files;
  Numbered root;
  FileSystemServer<Stateless> server{files, root};
};

// `pair` is `REQUEST+REQUEST`, with `_of_one_file` after it if it is.
void Share(std::string_view pair) {
  // Any file: nothing reads it.
  std::string path = ::testing::TempDir() + "/device.XXXXXX";
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor device,
                       bedrock::syscalls::mkstemp(path));
  std::vector<int> cpus = Cpus();
  ASSERT_GE(cpus.size(), 2);
  bool is_one_file = absl::ConsumeSuffix(&pair, "_of_one_file");
  std::pair<std::string_view, std::string_view> requests =
      absl::StrSplit(pair, '+');
  auto served = std::make_unique<Served>();
  bedrock::AnswerInTurn([&](int thread) -> absl::AnyInvocable<void()> {
    auto index = static_cast<size_t>(thread);
    // A server has a thread for each CPU, and KernelHolds a table.
    CHECK_OK(bedrock::syscalls::sched_setaffinity(
        0, bedrock::CpuSetOf(cpus.at(index))));
    uint64_t file = is_one_file ? kFile : kFile + index;
    auto asker = std::make_unique<Asker>(device, static_cast<uint16_t>(thread),
                                         served->server, file);
    std::string_view mine = thread == 0 ? requests.first : requests.second;
    return [own = std::move(asker), mine] { own->Ask(mine); };
  });
}

TEST(SharedMemoryTest, IsWhatTheListSays) {
  constexpr std::array<std::string_view, 14> kPairs = {
      "getattr+getattr",
      "lookup+lookup",
      "readlink+readlink",
      "readdir+readdir",
      "open+open",
      "read+read",
      "write+write",
      "getattr+lookup",
      "getattr+getattr_of_one_file",
      "lookup+lookup_of_one_file",
      "getattr+lookup_of_one_file",
      "open+open_of_one_file",
      "read+read_of_one_file",
      "read+write_of_one_file",
  };
  bedrock::ExpectSharedMemory(kPairs, Share);
}

}  // namespace
}  // namespace fusewire
