# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""SOURCES: what //kernel/claims has claims about."""

# Each function with claims, `FUNCTION.c`, and the source of the kernel that it
# is in. //tools:licenses says of each file of claims that it is GPL-2.0-only.
SOURCES = {
    "fuse_copy_out_args": "fs/fuse/dev.c",
    "fuse_dev_do_write": "fs/fuse/dev.c",
    "fuse_dev_end_requests": "fs/fuse/dev.c",
    "fuse_file_io_release": "fs/fuse/iomode.c",
    "fuse_file_put": "fs/fuse/file.c",
    "fuse_uring_commit_fetch": "fs/fuse/dev_uring.c",
}
