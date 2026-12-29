// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/connection.h"

#include <fcntl.h>
#include <linux/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "fusewire/connection_end.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_answer.h"
#include "fusewire/init_choice.h"
#include "fusewire/ring_server.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"

namespace fusewire {
namespace {

// Starts `threads`, as many as `server` wants and as fits this machine.
absl::Status StartHere(const RequestServer &server, RingServer &threads) {
  if (server.one_thread()) {
    ASSIGN_OR_RETURN(int queues, PossibleCpus());
    return threads.StartOne(static_cast<uint16_t>(queues));
  }
  ASSIGN_OR_RETURN(std::vector<RingThread> plan, RingThreadsHere());
  return threads.Start(plan);
}

}  // namespace

absl::StatusOr<absl_nonnull std::unique_ptr<Connection>> Connection::Start(
    const bedrock::FileDescriptor &device, const std::string &mountpoint,
    absl::FunctionRef<absl::StatusOr<dcfs::InitChoice>(const dcfs::InitOffer &)>
        choose,
    RequestServer &server, bedrock::BlockingPool &pool) {
  // AT_STATX_DONT_SYNC sends no request, which nobody would answer yet.
  ASSIGN_OR_RETURN(struct statx root,
                   bedrock::BackingStatx(bedrock::DirFd::Cwd(), mountpoint,
                                         AT_STATX_DONT_SYNC, STATX_TYPE));
  ASSIGN_OR_RETURN(ConnectionAbort abort,
                   ConnectionAbort::Open(root.stx_dev_minor));
  // From here on its destructor ends the connection.
  auto connection = absl::WrapUnique(new Connection(std::move(abort)));
  ASSIGN_OR_RETURN(size_t payload_size, AnswerInit(device, choose));
  dev_t mount = makedev(root.stx_dev_major, root.stx_dev_minor);
  connection->threads_.emplace(device, mount, payload_size, server, pool,
                               connection->on_failure_);
  RETURN_IF_ERROR(StartHere(server, *connection->threads_));
  return connection;
}

Connection::~Connection() { End(); }

void Connection::End() const {
  bedrock::LogIfFailed(abort_.Abort(), "the end of a FUSE connection");
}

absl::Status Connection::Serve(const bedrock::FileDescriptor &stop) {
  if (threads_.has_value()) {
    if (absl::Status ended = WaitForEnd(threads_->ended(), stop, abort_);
        !ended.ok()) {
      // The threads wait for the end, which has not come.
      Fail(ended);
    }
    threads_.reset();
  }
  absl::MutexLock lock(mutex_);
  return failure_;
}

void Connection::Fail(const absl::Status &failure) {
  {
    absl::MutexLock lock(mutex_);
    failure_.Update(failure);
  }
  End();
}

}  // namespace fusewire
