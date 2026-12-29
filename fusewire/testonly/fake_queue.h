// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_TESTONLY_FAKE_QUEUE_H_
#define FUSEWIRE_TESTONLY_FAKE_QUEUE_H_

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <liburing/io_uring.h>
#include <linux/fuse.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "absl/base/nullability.h"
#include "bedrock/span_of.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"

namespace fusewire {

// The kernel's side of one slot: it reads the entries that the kernel would,
// and writes a request where the slot said to.
class FakeQueue final : public co::Io {
 public:
  std::optional<int> Submit(co::Operation &operation) override {
    operation_ = &operation;
    std::optional<co::RingEntry> entry = operation.Entry();
    if (!entry.has_value()) return operation.Call();
    entry_ = *entry;
    std::ranges::copy(
        entry_.command().first<sizeof(command_)>(),
        std::as_writable_bytes(bedrock::SpanOf(&command_, 1)).begin());
    if (entry_.sqe.cmd_op == FUSE_IO_URING_CMD_REGISTER) {
      std::span<const iovec> buffers = bedrock::SpanOf(
          // An entry holds an address as a number.
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          reinterpret_cast<const iovec *>(entry_.sqe.addr), entry_.sqe.len);
      headers_ = static_cast<fuse_uring_req_header *>(buffers[0].iov_base);
      payload_ = bedrock::SpanOf(static_cast<char *>(buffers[1].iov_base),
                                 buffers[1].iov_len);
    }
    if (entry_.sqe.cmd_op == FUSE_IO_URING_CMD_ADD_BUFPOOL) {
      pool_ = bedrock::SpanOf(
          // An entry holds an address as a number.
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          reinterpret_cast<char *>(command_.bufpool.uaddr),
          command_.bufpool.len);
    }
    return std::nullopt;
  }
  void Cancel(co::Operation &operation) override;
  co::Inbox &inbox() override { return inbox_; }

  // Hands the slot a request.
  void Send(uint32_t opcode, uint64_t unique, std::string_view op_header,
            std::string_view payload, uint64_t nodeid = 0) {
    WriteHeaders(opcode, unique, op_header, payload.size(), nodeid);
    headers_->ring_ent_in_out.flags = 0;
    std::ranges::copy(payload, payload_.begin());
    operation_->Finish(0);
  }
  // The same for a slot whose queue has a pool: with the payload at `offset` of
  // that.
  void SendFromPool(uint32_t opcode, uint64_t unique, std::string_view payload,
                    uint32_t offset) {
    payload_ = pool_.subspan(offset);
    headers_->ring_ent_in_out.offset = offset;
    Send(opcode, unique, "", payload);
  }
  // The same without the payload, whose `size` bytes are in pages.
  void SendPages(uint32_t opcode, std::string_view op_header, uint32_t size,
                 uint32_t offset) {
    WriteHeaders(opcode, /*unique=*/1, op_header, size, /*nodeid=*/0);
    headers_->ring_ent_in_out.flags = FUSE_URING_ENT_ZERO_COPY;
    headers_->ring_ent_in_out.offset = offset;
    operation_->Finish(0);
  }
  // Ends a command that no request answers.
  void Succeed() { operation_->Finish(0); }
  void Fail(int error) { operation_->Finish(-error); }

  const io_uring_sqe &entry() const { return entry_.sqe; }
  const fuse_uring_cmd_req &command() const { return command_; }
  std::span<const char> payload_buffer() const { return payload_; }
  std::span<char> pool() const { return pool_; }
  fuse_out_header reply_header() const {
    return bedrock::Load<fuse_out_header>(headers_->in_out);
  }
  std::string_view reply() const {
    return {payload_.data(), headers_->ring_ent_in_out.payload_sz};
  }

  static constexpr uint64_t kCommitId = 43;

 private:
  void WriteHeaders(uint32_t opcode, uint64_t unique,
                    std::string_view op_header, size_t payload_size,
                    uint64_t nodeid) {
    fuse_in_header header = {};
    header.len =
        static_cast<uint32_t>(sizeof(header) + op_header.size() + payload_size);
    header.opcode = opcode;
    header.unique = unique;
    header.nodeid = nodeid;
    bedrock::Store(headers_->in_out, header);
    std::ranges::copy(op_header, std::span(headers_->op_in).begin());
    headers_->ring_ent_in_out.commit_id = kCommitId;
    headers_->ring_ent_in_out.payload_sz = static_cast<uint32_t>(payload_size);
  }

  // Nothing answers here.
  co::Inbox inbox_{[] {}};
  co::Operation *absl_nullable operation_ = nullptr;
  co::RingEntry entry_ = {};
  fuse_uring_cmd_req command_ = {};
  fuse_uring_req_header *absl_nullable headers_ = nullptr;
  std::span<char> payload_;
  // What ADD_BUFPOOL gave.
  std::span<char> pool_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_TESTONLY_FAKE_QUEUE_H_
