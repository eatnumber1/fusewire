// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The WRITE whose data is not copied, for every header, opcode header and size.
#include <linux/fuse.h>

#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <span>
#include <variant>

#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "fusewire/fuse_wire.h"
#include "gtest/gtest.h"
#include "proofs/request_len.h"

namespace dcfs {
namespace {

using ::bedrock::Any32;
using ::bedrock::Any64;
using ::bedrock::Either;

PROVED_TEST(ZeroCopyWriteProof, IsDecodedIfItsSizesAgree) {
  fuse_write_in write = {};
  write.fh = Any64("fh");
  write.offset = Any64("offset");
  write.size = Any32("write.size");
  write.write_flags = Any32("write_flags");
  write.flags = Any32("flags");
  // chosen: distinct values. Its decoding is that of any request.
  fuse_in_header header = {};
  header.nodeid = 1;
  header.unique = 2;
  header.opcode = FUSE_WRITE;
  // What the kernel has put into the pages.
  uint32_t size = write.size;
  uint64_t whole = sizeof(header) + sizeof(write) + uint64_t{size};
  // As one of the kernels counts it, in 32 bits.
  uint32_t beside = kLenBesideArgumentsOfAnyKernel.front();
  for (uint32_t other : std::span(kLenBesideArgumentsOfAnyKernel).subspan(1)) {
    if (Either("another kernel")) beside = other;
  }
  header.len = beside + static_cast<uint32_t>(sizeof(write)) + size;
  // No request has so much data that its len does not fit: it is at most
  // max_write.
  bool as_sent = whole <= std::numeric_limits<uint32_t>::max();
  if (Either("another size")) {
    size = Any32("size");
    as_sent = false;
  }
  if (Either("another header")) {
    as_sent = false;
    header.len = Any32("len");
    header.opcode = Any32("opcode");
    header.total_extlen = static_cast<uint16_t>(Any32("total_extlen"));
  }

  auto header_bytes = std::bit_cast<std::array<char, sizeof(header)>>(header);
  auto write_bytes = std::bit_cast<std::array<char, sizeof(write)>>(write);
  auto decoded = DecodeZeroCopyWrite(header_bytes, write_bytes, size);
  bool good = header.opcode == FUSE_WRITE && header.total_extlen == 0 &&
              write.size == size && header.len == whole;
  SOMETIMES(good);
  SOMETIMES(!good);
  const auto *request =
      decoded.ok() ? std::get_if<WriteRequest>(&decoded->body) : nullptr;
  EXPECT_EQ(request != nullptr, good);
  // What a kernel sends is decoded.
  EXPECT_TRUE(good || !as_sent);
  if (request == nullptr) return;
  EXPECT_EQ(decoded->header.nodeid, header.nodeid);
  EXPECT_EQ(decoded->header.unique, header.unique);
  EXPECT_EQ(request->fh, write.fh);
  EXPECT_EQ(request->offset, write.offset);
  EXPECT_EQ(request->flags, write.flags);
  EXPECT_TRUE(request->data.empty());
  EXPECT_EQ(request->cache, (write.write_flags & FUSE_WRITE_CACHE) != 0);
  EXPECT_EQ(request->kill_suidgid,
            (write.write_flags & FUSE_WRITE_KILL_SUIDGID) != 0);
}

}  // namespace
}  // namespace dcfs
