// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/transfer.h"

#include <sys/types.h>

#include <concepts>
#include <cstddef>
#include <type_traits>
#include <variant>

#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "ringwork/co.h"
#include "ringwork/registered_buffer.h"
#include "ringwork/syscalls.h"

namespace fusewire {

template <typename Byte>
  requires std::same_as<std::remove_const_t<Byte>, char>
co::Co<absl::StatusOr<size_t>> Transfer<Byte>::ReadFrom(
    const bedrock::FileDescriptor &file, off_t offset) const
  requires(!std::is_const_v<Byte>)
{
  const auto *pages = std::get_if<co::syscalls::RegisteredBuffer>(&place_);
  if (pages != nullptr) return co::syscalls::pread(file, *pages, offset);
  return co::syscalls::pread(file, copied().data(), copied().size(), offset);
}

template <typename Byte>
  requires std::same_as<std::remove_const_t<Byte>, char>
co::Co<absl::StatusOr<size_t>> Transfer<Byte>::WriteTo(
    const bedrock::FileDescriptor &file, off_t offset) const
  requires std::is_const_v<Byte>
{
  const auto *pages = std::get_if<co::syscalls::RegisteredBuffer>(&place_);
  if (pages != nullptr) return co::syscalls::pwrite(file, *pages, offset);
  return co::syscalls::pwrite(file, copied().data(), copied().size(), offset);
}

template class Transfer<char>;
template class Transfer<const char>;

}  // namespace fusewire
