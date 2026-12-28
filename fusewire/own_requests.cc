// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/own_requests.h"

#include <linux/fuse.h>

#include <cerrno>
#include <cstddef>
#include <utility>

#include "absl/algorithm/container.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/thread.h"
#include "fusewire/ring_slot.h"
#include "fusewire/ring_threads.h"
#include "ringwork/co.h"

namespace fusewire {
namespace {

// What nobody reads.
co::Co<absl::StatusOr<size_t>> Answer(RingSlot &slot) {
  bedrock::Store(slot.reply_payload(), fuse_statfs_out{});
  co_return sizeof(fuse_statfs_out);
}

// Whether a call failed because the connection has ended. The kernel finds no
// mount of that number then, which is EINVAL, or drops the request.
bool IsEnd(const absl::Status &called) {
  int error = bedrock::StatusToErrno(called);
  return error == EINVAL || error == ENOTCONN || error == ECONNABORTED;
}

}  // namespace

absl::Status OwnRequests::Ask(int cpu) {
  absl::MutexLock lock(mutex_);
  callers_.remove_if([](const Caller &caller) { return caller.ended; });
  Caller &caller = callers_.emplace_back();
  absl::StatusOr<bedrock::Thread> thread = bedrock::Thread::Start(
      {.name = absl::StrCat("fuse-ask-", cpu), .affinity = OnlyCpu(cpu)},
      [this, &caller] { Call(caller); });
  if (!thread.ok()) {
    callers_.pop_back();
    return thread.status();
  }
  caller.thread.emplace(*std::move(thread));
  return absl::OkStatus();
}

void OwnRequests::Call(Caller &caller) {
  absl::Status called =
      bedrock::syscalls::ustat_in_own_process(mount_, caller.process).status();
  if (!IsEnd(called)) {
    bedrock::LogIfFailed(called, "a request for one that waits for a slot");
  }
  absl::MutexLock lock(mutex_);
  caller.ended = true;
}

bool OwnRequests::IsOurs(const fuse_in_header &request) {
  // The pid of a program outside this pid namespace is 0.
  if (request.opcode != FUSE_STATFS || request.pid == 0) return false;
  absl::MutexLock lock(mutex_);
  return absl::c_any_of(callers_, [&](const Caller &caller) {
    return std::cmp_equal(caller.process.load(), request.pid);
  });
}

// No coroutine, so that a request costs no other than the server's.
[[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> OwnRequests::Serve(
    RingSlot &slot) {
  return IsOurs(slot.header()) ? Answer(slot) : server_.Serve(slot);
}

}  // namespace fusewire
