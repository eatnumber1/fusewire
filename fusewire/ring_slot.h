// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_RING_SLOT_H_
#define FUSEWIRE_RING_SLOT_H_

#include <linux/fuse.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/unforked_memory.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/payload_pool.h"
#include "ringwork/co.h"
#include "ringwork/registered_buffer.h"

namespace fusewire {

class RingSlot;

// What answers the requests that slots get.
class SlotServer {
 public:
  SlotServer() = default;
  SlotServer(const SlotServer &) = delete;
  SlotServer &operator=(const SlotServer &) = delete;
  SlotServer(SlotServer &&) = delete;
  SlotServer &operator=(SlotServer &&) = delete;
  virtual ~SlotServer();

  // Writes the reply to the request in `slot` over its `reply_payload()`, and
  // returns its size; or an error, whose errno the program gets
  // (bedrock::StatusToErrno). `slot` has the request only until the first
  // write.
  //
  // It is cancelled when the connection has ended, and nobody gets its reply.
  // It is also cancelled when a signal interrupts the program: what it awaits
  // then gives ECANCELED, and if it returns that the program gets EINTR. A
  // change that is made has to be answered as made, so what follows it is
  // co::Shielded. Linux v6.18 says nothing of a signal from before the request
  // is sent, so a program may still wait for the whole of it.
  virtual co::Co<absl::StatusOr<size_t>> Serve(RingSlot &slot) = 0;

  // A coroutine of Serve has ended, and its reply is not sent yet. On its
  // thread, which this must not block.
  virtual void Served() {}
};

// What answers all requests of a connection, also those that come beside the
// slots.
class RequestServer : public SlotServer {
 public:
  // Declared again so that a call of it can't lead to AfterForgets, which is
  // no RequestServer. The proof that coroutines do bounded work
  // (@bedrock//tools/bounded) would see one in another without end.
  co::Co<absl::StatusOr<size_t>> Serve(RingSlot &slot) override = 0;

  // The kernel has dropped `forgets`: it no longer counts these lookups of
  // these nodes. It may say so before the coroutine that replied with the
  // lookup has gone on, so a lookup counts before its reply. Called on one of
  // the threads, which it must not block. A request that ForgetsFirst wants
  // after these waits until it has ended, so it must not wait for a request.
  // It is co::Shielded. What it fails with is only logged. A FUSE_FORGET that
  // comes as a request is Serve's, and is answered: that is how the kernel
  // gives up an entry of a FUSE_READDIRPLUS
  // (fs/fuse/readdir.c:fuse_force_forget, Linux v6.18).
  virtual co::Co<absl::Status> Forget(
      std::span<const dcfs::ForgetOne> forgets) = 0;

  // Whether the request in `slot` is to be served after every forget that the
  // kernel queued before it. They come another way, so it may pass them. Asked
  // on the request's thread before Serve. One that is cancelled meanwhile is
  // served at once.
  virtual bool ForgetsFirst(const RingSlot &slot) const;

  // What the server does beside its requests. Called once, on one of the
  // threads, when the kernel can send requests, unless the connection has ended
  // by then. It must not block the thread. It is cancelled when the connection
  // has ended, which waits for it, and may end before. What it fails with ends
  // the connection, except for ECANCELED after its cancel. Without it: nothing.
  virtual co::Co<absl::Status> Work();

  // Whether it can serve a request whose data is in the pages of a program
  // (RingSlot::pages). The queues are then made for that where the kernel does
  // it: Linux 7.3 and CAP_SYS_ADMIN. Each has then at most as many slots as
  // PayloadPool has buffers, 4095 of 1 MiB, and no request more is served until
  // one is answered. Data is copied as before where AnswerInit's size is not
  // exact.
  virtual bool zero_copy() const { return false; }
};

// Memory that the kernel puts one request at a time into and takes its reply
// from: an entry of FUSE over io_uring (fs/fuse/dev_uring.c, Linux v6.18).
//
//   absl::Status ended = co_await slot.Serve(server);
//
// The kernel writes to it while one of the two coroutines waits for it, and
// io_uring cannot cancel that: it ends with a request, or with ENOTCONN or
// ECONNABORTED once the connection has ended. One that starts in a scope that
// is cancelled already gives ECANCELED, and the kernel sees no command.
class RingSlot {
 public:
  // For the kernel's queue `queue`, which is that of the CPU of this number.
  // `device` is the FUSE device and outlives this. The kernel refuses a
  // `payload_size` below the largest request or reply of the connection.
  RingSlot(const bedrock::FileDescriptor &device, uint16_t queue,
           size_t payload_size);
  // The same for a queue that has `pool` (PayloadPool::GiveTo), which outlives
  // this. For zero copy the kernel puts the pages of a request at `place` of
  // the table of buffers of the ring that this is registered with. No other
  // slot of the ring has that place, and the table is larger.
  RingSlot(const bedrock::FileDescriptor &device, uint16_t queue,
           PayloadPool &pool, uint16_t place);
  RingSlot(const RingSlot &) = delete;
  RingSlot &operator=(const RingSlot &) = delete;
  RingSlot(RingSlot &&) = delete;
  RingSlot &operator=(RingSlot &&) = delete;
  ~RingSlot() = default;

  // Gives this to the kernel, once, and waits for the first request. EAGAIN
  // before the reply to FUSE_INIT has granted FUSE_OVER_IO_URING, and ENOMEM
  // when there was no memory for the payload.
  co::Co<absl::Status> Register();

  // Registers this, and for as long as the connection lasts has `server` serve
  // each request, one after the other, and sends its replies. The kernel fails
  // the call of a program with EIO or EINVAL when it cannot use a reply, and
  // says nothing here. It answers a FUSE_NOTIFY_REPLY itself, which only a
  // TakeWaitingRequest asks for. Returns how the last command ended. `server`
  // and this outlive the co::Request that runs it.
  co::Co<absl::Status> Serve(SlotServer &server);

  // Cancels the server's coroutine if Serve waits for one that answers the
  // request `unique`, and otherwise does nothing. On the thread of Serve, and
  // not from a coroutine.
  void Interrupt(uint64_t unique);
  // Whether the kernel has put the request `unique` here, and no other since:
  // it may be answered already, or on its way to Serve. From any thread. The
  // kernel sends the interrupt of a request only once it is here
  // (fs/fuse/dev_uring.c:fuse_uring_prepare_send, Linux v6.18).
  bool Has(uint64_t unique) const;
  // Whether Serve waits for the server's coroutine. On the thread of Serve.
  bool serving() const { return serving_.has_value(); }

  // This and what follows only once Register has given a request.
  //
  // The request, until its reply. The parts that /dev/fuse gives as one message
  // are apart here.
  const fuse_in_header &header() const { return header_; }
  // The struct of the opcode. The kernel leaves an older request's bytes here
  // when the opcode has none, as FUSE_LOOKUP.
  std::span<const char> op_header() const { return buffers_->op_in; }
  // All that follows it: names, or the data of a write. Nothing for a write
  // whose data is in `pages()`.
  std::span<const char> payload() const {
    return payload_.first(zero_copy() ? 0
                                      : buffers_->ring_ent_in_out.payload_sz);
  }

  // The request, decoded, or why it can't be (dcfs::DecodeRingRequest). It
  // views the memory of this, and lasts until the next call or request.
  const absl::StatusOr<dcfs::DecodedRequest> &Decode();

  // Where to write the reply. It is the memory of `payload()`. Nothing for a
  // read into `pages()`. In a queue that has a pool, a request that has no
  // payload and gets none in its reply, such as an FSYNC, must leave this
  // alone: it may be another request's.
  std::span<char> reply_payload() { return payload_; }

  // The pages of the program, or of the kernel's cache, that a FUSE_READ is to
  // fill or that have the data of a FUSE_WRITE, until the reply. Only for this
  // thread's ring. Empty if the request's payload is copied, as each is that is
  // no read or write of a file opened with FOPEN_IO_URING_ZERO_COPY.
  std::optional<co::syscalls::RegisteredBuffer> pages() const;

 private:
  // Makes the header of the reply that the server answered, or of its failure.
  void PutReplyHeader(const absl::StatusOr<size_t> &size);
  // Makes the header of a reply with the first `size` bytes of
  // `reply_payload()` and with `error`, 0 or a negative errno.
  void PutReplyHeader(int error, size_t size);
  // Has `entry` send the reply and wait for the next request.
  void PrepareCommit(co::RingEntry &entry) const;
  // Takes in the request that the kernel has written.
  void TakeRequest();
  // Whether the kernel has not copied the data of the request.
  bool zero_copy() const {
    return (buffers_->ring_ent_in_out.flags & FUSE_URING_ENT_ZERO_COPY) != 0;
  }

  const bedrock::FileDescriptor &device_;
  const uint16_t queue_;
  // The kernel copies these through the page tables, so a fork takes nothing
  // from them (fs/fuse/dev_uring.c:copy_header_to_ring, Linux v6.18 and v7.3).
  const std::unique_ptr<fuse_uring_req_header> buffers_;
  // Its size is of address space, and memory comes with its use. Register
  // returns the failure to make it. None with a pool.
  absl::StatusOr<bedrock::UnforkedMemory> own_payload_;
  PayloadPool *absl_nullable pool_ = nullptr;
  uint16_t place_ = 0;
  // The memory for the payloads of the request and its reply.
  std::span<char> payload_;
  fuse_in_header header_ = {};
  // What the last Decode made.
  std::optional<absl::StatusOr<dcfs::DecodedRequest>> decoded_;
  // Of the request that Serve has the server answer. Empty between requests.
  std::optional<co::CancelSource> serving_;
  // Whether that request was interrupted.
  bool interrupted_ = false;
};

// Has a free slot of the caller's CPU take a request that waits because it
// found none: only the answer to another request makes the kernel look for such
// a one (fs/fuse/dev_uring.c:fuse_uring_next_fuse_req, Linux v6.18). So this
// has the kernel send a request of its own, FUSE_NOTIFY_REPLY, to that slot.
//
// `node` is a regular file that the kernel has, else this fails with EINVAL or
// ENOENT. `count` differs from call to call.
absl::Status TakeWaitingRequest(const bedrock::FileDescriptor &device,
                                uint64_t node, uint64_t count);

}  // namespace fusewire

#endif  // FUSEWIRE_RING_SLOT_H_
