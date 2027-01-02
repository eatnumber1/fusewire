// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef BENCH_PARALLEL_BENCH_H_
#define BENCH_PARALLEL_BENCH_H_

// How much faster does a server answer with more CPUs, and how long do its
// readers wait while another program writes? A Store answers the requests, and
// is what is compared. Around it are the FUSE mount, fusewire's ring server and
// the programs that ask, each bound to a CPU.
//
// The ring server answers a request on the CPU that its program runs on. So
// what runs at the same time is the requests of different CPUs.

#include <sys/stat.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"

namespace parallel_bench {

// The files that the programs ask for. Each has names of its own.
struct Tree {
  // chosen: one for each CPU of the machines that we have.
  static constexpr size_t kPrograms = 8;
  // chosen: more than one page of a database has.
  static constexpr size_t kNodes = 1000;
  // chosen: more than one reply has room for.
  static constexpr size_t kListed = 200;

  // How many programs at most.
  size_t programs = kPrograms;
  // In the directory `own<program>`: `file<i>`, and `link<i>`.
  size_t files = kNodes;
  size_t links = kNodes;
  // In the directory `list<program>`: `file<i>`.
  size_t listed = kListed;
};
struct TreeNode {
  uint64_t node = 0;
  uint64_t parent = 0;
  std::string name = {};
  // With its type.
  mode_t mode = 0;
  // Of a link.
  std::string target = {};
};
// The root, which has no name, and all in it, each after its parent. The last
// is the empty directory `made`, where the writer makes its files. A Store may
// give them other numbers, but for the root, which is always 1.
std::vector<TreeNode> NodesOf(const Tree &tree);

// Gives an entry of a listing. A read from `next_offset` on gives the one after
// it. False if the reply has no room for this one, which then is not in it.
using AddEntry = absl::FunctionRef<bool(std::string_view name, uint64_t node,
                                        mode_t mode, uint64_t next_offset)>;

// What answers the requests. The kernel keeps no name, no attributes, no target
// of a link and no listing, so each request of a program comes here. The reads
// are called on the thread of the ring, which answers nothing else until they
// return.
class Store {
 public:
  // What one call at a time uses, such as a connection to a database.
  class Reader {
   public:
    Reader() = default;
    virtual ~Reader();
    Reader(const Reader &) = delete;
    Reader &operator=(const Reader &) = delete;
    Reader(Reader &&) = delete;
    Reader &operator=(Reader &&) = delete;
  };

  Store() = default;
  virtual ~Store();
  Store(const Store &) = delete;
  Store &operator=(const Store &) = delete;
  Store(Store &&) = delete;
  Store &operator=(Store &&) = delete;

  // Called once for each serving thread, before the first request of a mount.
  // The readers go when the mount does, and the next mount has new ones. Where
  // a CPU has one serving thread, a reader stays with that thread.
  virtual absl::StatusOr<absl_nonnull std::unique_ptr<Reader>> MakeReader() = 0;

  // These run on several threads at once, each with a reader of its own.
  virtual absl::Status GetAttr(Reader &reader, uint64_t node,
                               struct stat &attr) = 0;
  // ENOENT if there is no such name.
  virtual absl::StatusOr<uint64_t> Lookup(Reader &reader, uint64_t parent,
                                          std::string_view name,
                                          struct stat &attr) = 0;
  virtual absl::StatusOr<std::string> ReadLink(Reader &reader,
                                               uint64_t node) = 0;
  // Gives the entries after `offset`, 0 at first, until `add` says no. "." and
  // ".." are not needed.
  virtual absl::Status List(Reader &reader, uint64_t directory, uint64_t offset,
                            AddEntry add) = 0;

  // The writer's, one at a time, on a thread that may block: a new empty file,
  // and the fsync(2) of its directory.
  virtual absl::StatusOr<uint64_t> Make(uint64_t parent, std::string_view name,
                                        struct stat &attr) = 0;
  virtual absl::Status Sync(uint64_t directory) = 0;
};

// Answers with constants: what is left is the cost of all that is not the
// Store.
absl_nonnull std::unique_ptr<Store> MakeEmptyStore(const Tree &tree);

struct NamedStore {
  std::string name;
  Store &store;
};

struct Options {
  // chosen: the cores of the machine that we measure on.
  static constexpr size_t kMostCpus = 4;
  // chosen: enough to show a store's bad round.
  static constexpr size_t kRounds = 5;

  // An empty directory, for the mounts.
  std::string mountpoint;
  Tree tree;
  // How many CPUs serve, each with one program that asks. One line of the
  // report each.
  std::vector<size_t> cpus = {1, 2, kMostCpus};
  // At most CpuShare::kMostThreads. More than one helps only where a call
  // sleeps, and none of a Store's reads tells the server that it does.
  size_t threads_of_cpu = 1;
  // Where the writer runs, as an index of the CPUs of this process. It is there
  // beside the reader of that CPU.
  size_t writer_cpu = 0;
  size_t rounds = kRounds;
  absl::Duration length = absl::Seconds(1);
  // Also has many programs ask at once: all on one CPU, on two, and on each of
  // those that serve.
  bool bursts = true;
};

// Measures each of `stores` with each kind of request, with and without a
// writer, and prints a line for each. In a round each store has its turn, so
// that what else the machine does falls on all. The first error ends it. It
// runs as root where FUSE over io_uring is on.
absl::Status Measure(const std::vector<NamedStore> &stores,
                     const Options &options);

}  // namespace parallel_bench

#endif  // BENCH_PARALLEL_BENCH_H_
