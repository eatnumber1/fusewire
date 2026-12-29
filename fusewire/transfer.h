// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The data of a read or a write, for a file system that only passes it on.
#ifndef FUSEWIRE_TRANSFER_H_
#define FUSEWIRE_TRANSFER_H_

#include <sys/types.h>

#include <concepts>
#include <cstddef>
#include <span>
#include <type_traits>
#include <variant>

#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "ringwork/co.h"
#include "ringwork/registered_buffer.h"

namespace fusewire {

// The data of a request on its way between the program and a file: the file
// system says which file, and never sees the data. Where the kernel can, it is
// not copied through this process: this then stands for the memory of the
// program itself, or for the kernel's cache. Else it stands for memory of this
// process. It is good until the method that got it ends, and only on that
// method's thread.
//
// Moving the data can fail with EFAULT for the few files whose driver has none
// but the old methods, as /proc/self/mem (io_uring/rw.c:loop_rw_iter, Linux
// v7.3).
template <typename Byte>
  requires std::same_as<std::remove_const_t<Byte>, char>
class Transfer final {
 public:
  explicit Transfer(std::span<Byte> copied) : place_(copied) {}
  explicit Transfer(co::syscalls::RegisteredBuffer pages) : place_(pages) {}

  size_t size() const {
    const auto *pages = std::get_if<co::syscalls::RegisteredBuffer>(&place_);
    return pages != nullptr ? pages->size : copied().size();
  }

  // The transfer of all but the first `count` bytes.
  Transfer After(size_t count) const {
    const auto *pages = std::get_if<co::syscalls::RegisteredBuffer>(&place_);
    return pages != nullptr ? Transfer(pages->After(count))
                            : Transfer(copied().subspan(count));
  }

  // Fills the data from `file`, as pread(2).
  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> ReadFrom(
      const bedrock::FileDescriptor &file, off_t offset) const
    requires(!std::is_const_v<Byte>);

  // Writes the data to `file`, as pwrite(2).
  [[clang::coro_wrapper]] co::Co<absl::StatusOr<size_t>> WriteTo(
      const bedrock::FileDescriptor &file, off_t offset) const
    requires std::is_const_v<Byte>;

 private:
  // Only if there is no RegisteredBuffer.
  std::span<Byte> copied() const { return std::get<std::span<Byte>>(place_); }

  std::variant<std::span<Byte>, co::syscalls::RegisteredBuffer> place_;
};

extern template class Transfer<char>;
extern template class Transfer<const char>;

// What a Read is to fill, and what a Write is to write.
using ReadTransfer = Transfer<char>;
using WriteTransfer = Transfer<const char>;

}  // namespace fusewire

#endif  // FUSEWIRE_TRANSFER_H_
