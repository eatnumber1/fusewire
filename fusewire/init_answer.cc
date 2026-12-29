// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/init_answer.h"

// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <linux/fuse.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <variant>

#include "absl/functional/function_ref.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/ret_check.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/unforked_memory.h"
#include "fusewire/fuse_device.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"

namespace fusewire {
namespace {

// What fs/fuse/dev_uring.c:fuse_uring_create asks of a slot (Linux v6.18), or
// more: a kernel may lower the pages that the reply names.
PayloadSize SlotSize(const dcfs::InitLimits &limits) {
  // fs/fuse/fuse_i.h: FUSE_DEFAULT_MAX_PAGES_PER_REQ, when the reply names
  // none.
  constexpr size_t kDefaultPages = 32;
  size_t pages = std::max<size_t>(limits.max_pages, kDefaultPages);
  size_t least = std::max(size_t{FUSE_MIN_READ_BUFFER},
                          pages * bedrock::syscalls::page_size());
  return {.bytes = std::max(least, size_t{limits.max_write}),
          .exact = limits.max_write >= least};
}

}  // namespace

absl::StatusOr<PayloadSize> AnswerInit(
    const bedrock::FileDescriptor &device,
    absl::FunctionRef<absl::StatusOr<dcfs::InitChoice>(const dcfs::InitOffer &)>
        choose) {
  ASSIGN_OR_RETURN(bedrock::UnforkedMemory message,
                   bedrock::UnforkedMemory::OfSize(FUSE_MIN_READ_BUFFER));
  ASSIGN_OR_RETURN(size_t size, dcfs::ReadFuseDevice(device, message));
  ASSIGN_OR_RETURN(
      dcfs::DecodedRequest request,
      dcfs::DecodeDeviceMessage(message.bytes().first(size),
                                dcfs::SessionState::kAwaitingInit));
  const auto *init = std::get_if<dcfs::InitRequest>(&request.body);
  RET_CHECK(init != nullptr) << "opcode " << request.header.opcode;
  ASSIGN_OR_RETURN(dcfs::InitChoice choice, choose(init->offer));
  choice.grants.Grant(dcfs::InitFlag::kInitExt);
  choice.grants.Grant(dcfs::InitFlag::kParallelDirops);
  if (!choice.grants.Grant(dcfs::InitFlag::kOverIoUring)) {
    return bedrock::FailedPreconditionErrorBuilder()
           << "the kernel does not offer FUSE over io_uring to this mount";
  }

  auto body = dcfs::EncodeInit(choice.grants, choice.limits);
  auto header = dcfs::EncodeReplyHeader(request.header.unique,
                                        static_cast<uint32_t>(body.size()));
  std::array<struct iovec, 2> parts = {
      iovec{.iov_base = header.data(), .iov_len = header.size()},
      iovec{.iov_base = body.data(), .iov_len = body.size()}};
  RETURN_IF_ERROR(dcfs::WriteFuseDevice(device, parts));
  return SlotSize(choice.limits);
}

}  // namespace fusewire
