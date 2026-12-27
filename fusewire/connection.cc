// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/connection.h"

#include <fcntl.h>
#include <linux/stat.h>

#include <cstddef>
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
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "fusewire/connection_end.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_answer.h"
#include "fusewire/init_choice.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"
#include "ringwork/pool.h"

namespace fusewire {

absl::StatusOr<absl_nonnull std::unique_ptr<Connection>> Connection::Start(
    const bedrock::FileDescriptor &device, const std::string &mountpoint,
    absl::FunctionRef<absl::StatusOr<dcfs::InitChoice>(const dcfs::InitOffer &)>
        choose,
    RequestServer &server, co::ThreadPool &pool) {
  // AT_STATX_DONT_SYNC sends no request, which nobody would answer yet.
  ABSL_ASSIGN_OR_RETURN(struct statx root,
                        bedrock::BackingStatx(bedrock::DirFd::Cwd(), mountpoint,
                                              AT_STATX_DONT_SYNC, STATX_TYPE));
  ABSL_ASSIGN_OR_RETURN(ConnectionAbort abort,
                        ConnectionAbort::Open(root.stx_dev_minor));
  // From here on its destructor ends the connection.
  auto connection = absl::WrapUnique(new Connection(device, std::move(abort)));
  ABSL_ASSIGN_OR_RETURN(size_t payload_size, AnswerInit(device, choose));
  ABSL_ASSIGN_OR_RETURN(std::vector<RingThread> plan, RingThreadsHere());
  connection->threads_.emplace(device, payload_size, server, pool,
                               connection->on_failure_);
  ABSL_RETURN_IF_ERROR(connection->threads_->Start(plan));
  return connection;
}

Connection::~Connection() { End(); }

void Connection::End() const {
  bedrock::LogIfFailed(abort_.Abort(), "the end of a FUSE connection");
}

absl::Status Connection::Serve(const bedrock::FileDescriptor &stop) {
  if (absl::Status ended = WaitForEnd(device_, stop, abort_); !ended.ok()) {
    // The threads wait for the end, which has not come.
    Fail(ended);
  }
  threads_.reset();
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
