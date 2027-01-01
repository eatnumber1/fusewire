// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A connection of the kernel from its INIT to its end.
#ifndef FUSEWIRE_CONNECTION_H_
#define FUSEWIRE_CONNECTION_H_

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "fusewire/connection_end.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "fusewire/ring_server.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"

namespace fusewire {

// Serves a mount with the rings of `plan`, which RingThreadsHere makes, or
// OneRingThreadHere:
//
//   RETURN_IF_ERROR(RequireKernelRing());
//   ... opens /dev/fuse as `device`, and mounts it at `mountpoint` ...
//   FileSystemServer server(file_system);
//   ASSIGN_OR_RETURN(std::unique_ptr<Connection> connection,
//                    Connection::Start(device, mountpoint, choose, plan,
//                                      server, pool));
//   ... shows the mount to other programs ...
//   ASSIGN_OR_RETURN(EndedBy ended_by, connection->Serve(stop));
//
// A program that uses the mount before Start has returned waits, and gets an
// error if Start fails. So the mount is best made where no other program sees
// it.
class Connection {
 public:
  // Answers INIT with what `choose` returns (AnswerInit), and returns when the
  // kernel can send requests for every CPU. `server` answers them, on all
  // threads of `plan` at once, and `pool` carries out what a ring cannot
  // (RingServer). They and `device` outlive the connection.
  //
  // Around when it returns, `server` may get requests about the root that no
  // program sent: a process looks a name up there (OwnFile), through a copy of
  // the mount, so that this makes no unmount get EBUSY. Nothing waits for it.
  //
  // After an error the connection has ended, or ends when `device` is closed.
  static absl::StatusOr<absl_nonnull std::unique_ptr<Connection>> Start(
      const bedrock::FileDescriptor &device, const std::string &mountpoint,
      absl::FunctionRef<
          absl::StatusOr<dcfs::InitChoice>(const dcfs::InitOffer &)>
          choose,
      std::span<const RingThread> plan, RequestServer &server,
      bedrock::BlockingPool &pool);
  Connection(const Connection &) = delete;
  Connection &operator=(const Connection &) = delete;
  Connection(Connection &&) = delete;
  Connection &operator=(Connection &&) = delete;
  // Ends the connection and waits for its threads, which first cancel the
  // coroutines that still answer requests.
  ~Connection();

  // Waits until the connection has ended: by an unmount, or because `stop` is
  // readable, which this does not read, or because a thread or the server's
  // Work failed. The mount stays, as it does after the destructor. Then waits
  // for the threads, as the destructor does. The result is the first failure,
  // of a thread or of the wait, and without one what ended the connection.
  // Another call returns the same at once.
  absl::StatusOr<EndedBy> Serve(const bedrock::FileDescriptor &stop)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

 private:
  explicit Connection(ConnectionAbort abort) : abort_(std::move(abort)) {}

  // Has the connection end, and does not wait for that.
  void End() const;
  // Ends the connection because of `failure`, and keeps the first one. On any
  // thread.
  void Fail(const absl::Status &failure) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  const ConnectionAbort abort_;
  absl::Mutex mutex_;
  absl::Status failure_ ABSL_GUARDED_BY(mutex_);
  // What Serve found, if nothing failed.
  EndedBy ended_by_ = EndedBy::kStop;
  // A RingServer keeps a reference to it.
  struct OnFailure {
    void operator()(const absl::Status &failure) const {
      connection.Fail(failure);
    }
    Connection &connection;
  };
  const OnFailure on_failure_{*this};
  // Last: its threads use the members above until it is destroyed.
  std::optional<RingServer> threads_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_CONNECTION_H_
