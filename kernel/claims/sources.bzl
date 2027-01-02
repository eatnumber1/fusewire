# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""SOURCES: what //kernel/claims has claims about."""

# Each function with claims, `FUNCTION.c`, and the source of the kernel that it
# is in. //tools:licenses says of each file of claims that it is GPL-2.0-only.
SOURCES = {
    "btrfs_ioctl": "fs/btrfs/ioctl.c",
    "ext4_ioctl": "fs/ext4/ioctl.c",
    "fuse_copy_out_args": "fs/fuse/dev.c",
    "fuse_dev_do_write": "fs/fuse/dev.c",
    "fuse_dev_end_requests": "fs/fuse/dev.c",
    "fuse_file_io_release": "fs/fuse/iomode.c",
    "fuse_file_put": "fs/fuse/file.c",
    "fuse_uring_commit_fetch": "fs/fuse/dev_uring.c",
    "xfs_file_ioctl": "fs/xfs/xfs_ioctl.c",
}

# What the claims of each of these functions include by its name.
HEADERS = {
    "btrfs_ioctl": ["caller_memory.h"],
    "ext4_ioctl": ["caller_memory.h"],
    "xfs_file_ioctl": ["caller_memory.h"],
}

# The functions whose claims are compiled and proven for the first and the last
# release alone. Each release between is owed (DESIGN.md, section 11).
AT_THE_ENDS = [
    "btrfs_ioctl",
    "ext4_ioctl",
    "xfs_file_ioctl",
]
