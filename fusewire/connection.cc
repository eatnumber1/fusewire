// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/connection.h"

#include <fcntl.h>
#include <linux/mount.h>
#include <linux/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>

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
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "fusewire/connection_end.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_answer.h"
#include "fusewire/init_choice.h"
#include "fusewire/own_file.h"
#include "fusewire/ring_server.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"

namespace fusewire {
namespace {

// Starts `threads`, as many as fit this machine.
absl::Status StartHere(RingServer &threads) {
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
  // For the own file, which is made through it and not at the mountpoint: a
  // walk holds the mount that it goes through, so a program that unmounts
  // meanwhile would get EBUSY. Taken before the kernel has the answer to INIT,
  // so that no program that waits for the mount to answer can have unmounted it
  // yet.
  absl::StatusOr<bedrock::FileDescriptor> copy = bedrock::syscalls::open_tree(
      bedrock::DirFd::Cwd(), mountpoint, OPEN_TREE_CLONE);
  ASSIGN_OR_RETURN(PayloadSize payload, AnswerInit(device, choose));
  dev_t mount = makedev(root.stx_dev_major, root.stx_dev_minor);
  connection->threads_.emplace(device, mount, payload, server, pool,
                               connection->on_failure_);
  RETURN_IF_ERROR(StartHere(*connection->threads_));
  // Last, and nothing waits for it: programs may fill the queues before the
  // file is there, which only it could then empty.
  absl::Status started = copy.status();
  if (started.ok()) {
    started = connection->threads_->MakeOwnFile(*std::move(copy));
  }
  OwnFile::LogWithout(started);
  return connection;
}

Connection::~Connection() { End(); }

void Connection::End() const {
  bedrock::LogIfFailed(abort_.Abort(), "the end of a FUSE connection");
}

absl::StatusOr<EndedBy> Connection::Serve(const bedrock::FileDescriptor &stop) {
  if (threads_.has_value()) {
    absl::StatusOr<EndedBy> ended =
        WaitForEnd(threads_->ended(), stop, abort_);
    if (ended.ok()) {
      ended_by_ = *ended;
    } else {
      // The threads wait for the end, which has not come.
      Fail(ended.status());
    }
    threads_.reset();
  }
  absl::MutexLock lock(mutex_);
  RETURN_IF_ERROR(failure_);
  return ended_by_;
}

void Connection::Fail(const absl::Status &failure) {
  {
    absl::MutexLock lock(mutex_);
    failure_.Update(failure);
  }
  End();
}

}  // namespace fusewire
