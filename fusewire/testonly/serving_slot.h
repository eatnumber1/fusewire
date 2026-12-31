// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_TESTONLY_SERVING_SLOT_H_
#define FUSEWIRE_TESTONLY_SERVING_SLOT_H_

#include <cstddef>
#include <cstdint>
#include <optional>

#include "absl/status/status.h"
#include "bedrock/fd.h"
#include "fusewire/ring_slot.h"
#include "ringwork/io.h"

namespace fusewire {

// A slot that serves one request after the other with `server` and sends each
// reply, until a command fails.
class ServingSlot final : public SlotOwner {
 public:
  // `io`, `device` and `server` outlive this. The rest is RingSlot's.
  ServingSlot(co::Io &io, const bedrock::FileDescriptor &device,
              uint16_t queue, size_t payload_size, SlotServer &server)
      : io_(io), server_(server), slot_(device, queue, payload_size, *this) {}

  // Registers the slot. Once.
  void Start() { slot_.Fetch(io_); }

  // Answers at once if the server does.
  void Fetched(RingSlot &slot, const absl::Status &status) override;
  // Sends the reply if the server has made it since. For a test whose server
  // waited, after it has let that go on.
  void Answer();

  RingSlot &slot() { return slot_; }
  // How the last command failed. Empty while none has.
  const std::optional<absl::Status> &result() const { return result_; }

 private:
  co::Io &io_;
  SlotServer &server_;
  std::optional<absl::Status> result_;
  RingSlot slot_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_TESTONLY_SERVING_SLOT_H_
