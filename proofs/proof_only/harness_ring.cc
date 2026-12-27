// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// crux-llvm harness for one opcode (OPCODE) as the ring delivers it: for any
// header, any 128 bytes of `op_in` and any payload, DecodeRingRequest accepts
// exactly those whose opcode header and payload, set one after the other, the
// table's row places, and decodes each part to what they hold there. The
// opcode header has no length of its own: it is what `len` says beyond the
// header and the payload, and a proof reads that `len` as any number. The
// bytes of `op_in` behind it are an older request's, and any too. INIT, which
// no ring delivers, is refused whatever it holds.
#include <linux/fuse.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "bedrock/span_of.h"
#include "fusewire/decoder_reference.h"
#include "fusewire/fuse_wire.h"
#include "proofs/expectations.h"
#include "proofs/harness_common.h"

namespace dcfs {
namespace {

constexpr uint32_t kOpcode = OPCODE;
constexpr std::span<const RowItem> kRow = Row(kOpcode);
constexpr size_t kOpIn = sizeof(fuse_uring_req_header::op_in);

// The size of the opcode header of `row`: its struct, which is the first item.
constexpr size_t OpHeaderSize(std::span<const RowItem> row) {
  if (row.empty() || row[0].kind != RowItemKind::kStruct) return 0;
  return row[0].size;
}
constexpr size_t kOpHeader = OpHeaderSize(kRow);
static_assert(kOpHeader <= kOpIn, "a struct that the ring has no room for");

// Whether the row has a struct after its first item.
constexpr bool HasALaterStruct(std::span<const RowItem> row) {
  for (size_t i = 1; i < row.size(); ++i) {
    if (row[i].kind == RowItemKind::kStruct) return true;
  }
  return false;
}
static_assert(!HasALaterStruct(kRow), "a struct that is no opcode header");

// The most the payload takes: the row's other parts, and a tail.
constexpr size_t PayloadCapacity(std::span<const RowItem> row) {
  size_t total = kTail;
  for (const RowItem &item : row) {
    if (item.kind != RowItemKind::kStruct) total += Room(item, NAME_MAX_LEN);
  }
  return total;
}
constexpr size_t kMaxPayload = PayloadCapacity(kRow);

// Whether `len` is that of a request of `row` whose payload has `payload`
// bytes. Where nothing follows the row's struct, a later kernel may send a
// longer one, whose end is ignored, up to all of `op_in`.
bool IsLengthOf(std::span<const RowItem> row, size_t payload, size_t len) {
  size_t size = OpHeaderSize(row);
  size_t rest = kHeader + payload;
  bool may_have_grown = row.size() == (size > 0 ? 1 : 0);
  return len >= rest + size && len <= rest + (may_have_grown ? kOpIn : size);
}

}  // namespace
}  // namespace dcfs

int main() {
  dcfs::RowShape shape;
  shape.items.reserve(dcfs::kRow.size());
  for (const dcfs::RowItem &item : dcfs::kRow) shape.items.push_back(item);
  // The opcode header and the payload one after the other, as the device has
  // them; the payload is at the end, so that a read past it leaves the buffer.
  dcfs::Symbolic<dcfs::kOpHeader + dcfs::kMaxPayload> symbolic;
  dcfs::Symbolic<dcfs::kHeader> header_bytes;
  dcfs::Symbolic<dcfs::kOpIn> op_in;
  size_t size = dcfs::FirstLength(0, dcfs::kMaxPayload);
  std::span<const char> args = symbolic.Message(dcfs::kOpHeader + size);
  std::span<const char> payload = args.subspan(dcfs::kOpHeader);
  std::ranges::copy(args.first(dcfs::kOpHeader), op_in.bytes.begin());
  std::span<const char> header = header_bytes.Message(dcfs::kHeader);
  dcfs::AssumeOpcode(header, dcfs::kOpcode);

  auto in = dcfs::Load<fuse_in_header>(header);
  bool right_length = dcfs::IsLengthOf(dcfs::kRow, size, in.len);
  std::optional<dcfs::RowLayout> layout =
      dcfs::PlaceInRow(shape, std::string_view(args.data(), args.size()));
  bool expect = dcfs::kOpcode != FUSE_INIT && in.total_extlen == 0 &&
                right_length && layout.has_value();

  auto decoded = dcfs::DecodeRingRequest(
      header, std::span<const char>(op_in.bytes), payload);
  dcfs::Check(decoded.ok() == expect, "verdict");
#ifdef VACUITY_ACCEPT
  if (decoded.ok()) dcfs::Check(false, "vacuity-accept");
#endif
#ifdef VACUITY_REFUSE
  if (!decoded.ok()) dcfs::Check(false, "vacuity-refuse");
#endif
  if (decoded.ok() && layout.has_value()) {
    dcfs::CheckHeader(decoded->header, header);
    dcfs::CheckFields<dcfs::kOpcode>(dcfs::Disproof{}, decoded->body, args,
                                     *layout);
  }
  return 0;
}
