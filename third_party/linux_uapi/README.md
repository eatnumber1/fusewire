# linux_uapi: the kernel's FUSE protocol header

`//fusewire:fuse_wire` reads and writes the structs of the kernel's
`include/uapi/linux/fuse.h`. The toolchain's sysroot has an older copy
(protocol 7.41), which lacks `FUSE_COPY_FILE_RANGE_64` (7.45). So one version is
pinned in `MODULE.bazel` (`linux_uapi_fuse_h`), and the protocol that fusewire
speaks moves only by an edit of that pin.

`//fusewire:linux_uapi_fuse` is the library over it. A target that depends on it
finds this copy with `#include <linux/fuse.h>` before the sysroot's. Both define
the guard `_LINUX_FUSE_H`, so the first one included wins:
`fusewire/fuse_wire.cc` checks `FUSE_KERNEL_MINOR_VERSION` with a
`static_assert`.

## Licence

Line 1 of the file: `SPDX-License-Identifier: ((GPL-2.0 WITH
Linux-syscall-note) OR BSD-2-Clause)`. fusewire elects BSD-2-Clause. The header
holds structs and constants and no functions, and is used unmodified.

## Pins

- `linux_uapi_fuse_h`: Linux v7.3, protocol 7.46.
- `linux_uapi_fuse_h_6_12`, `_6_18` and `_latest`: Linux 6.12.122, 6.18.68 and
  7.3.9. `//fusewire:fuse_layout_test` compares what
  `fusewire/fuse_layout_facts.inc` lists (the structs, fields, opcodes and flags
  that fusewire uses) in each of them with the first.

The sha256 of each is that of the file downloaded from its URL. Those of v7.3
and 7.3.9 are equal: the header did not change between them.

## Updating the pin

1. Read the new protocol minor's changes in the header's changelog comment.
2. Change the URL's tag and the `sha256` in `MODULE.bazel`, and the versions
   here. Check that line 1 still states the same licence.
3. Raise the `static_assert` in `fusewire/fuse_wire.cc` to the new minor and run
   `bazel test //...`.
