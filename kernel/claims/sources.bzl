# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""SOURCES: what //kernel/claims has claims about."""

# Each function with claims, `FUNCTION.c`, and the source of the kernel that it
# is in. //tools:licenses says of each file of claims that it is GPL-2.0-only.
SOURCES = {
    "bad_inode_readlink": "fs/bad_inode.c",
    "btrfs_dir_file_operations": "fs/btrfs/inode.c",
    "btrfs_file_operations": "fs/btrfs/file.c",
    "btrfs_getattr": "fs/btrfs/inode.c",
    "btrfs_ioctl": "fs/btrfs/ioctl.c",
    "cap_inode_getsecurity": "security/commoncap.c",
    "do_get_acl": "fs/posix_acl.c",
    "ext4_dir_operations": "fs/ext4/dir.c",
    "ext4_file_operations": "fs/ext4/file.c",
    "ext4_getattr": "fs/ext4/inode.c",
    "ext4_ioctl": "fs/ext4/ioctl.c",
    "ext4_xattr_get": "fs/ext4/xattr.c",
    "fstatfs": "fs/statfs.c",
    "fuse_copy_out_args": "fs/fuse/dev.c",
    "fuse_dev_do_write": "fs/fuse/dev.c",
    "fuse_dev_end_requests": "fs/fuse/dev.c",
    "fuse_file_io_release": "fs/fuse/iomode.c",
    "fuse_file_put": "fs/fuse/file.c",
    "fuse_uring_commit_fetch": "fs/fuse/dev_uring.c",
    "getdents64": "fs/readdir.c",
    "getxattr": "fs/xattr.c",
    "ioctl": "fs/ioctl.c",
    "ns_get_name": "fs/nsfs.c",
    "proc_ns_readlink": "fs/proc/namespaces.c",
    "proc_pid_readlink": "fs/proc/base.c",
    "statx": "fs/stat.c",
    "vfs_readlink": "fs/namei.c",
    "xfs_file_ioctl": "fs/xfs/xfs_ioctl.c",
    "xfs_file_operations": "fs/xfs/xfs_file.c",
    "xfs_vn_getattr": "fs/xfs/xfs_iops.c",
}

# What the claims of each of these functions include by its name.
HEADERS = {
    "bad_inode_readlink": ["caller_memory.h"],
    "btrfs_getattr": ["caller_memory.h"],
    "btrfs_ioctl": ["caller_memory.h"],
    "cap_inode_getsecurity": [
        "caller_memory.h",
        "xattr_value.h",
    ],
    "do_get_acl": [
        "caller_memory.h",
        "xattr_value.h",
    ],
    "ext4_getattr": ["caller_memory.h"],
    "ext4_ioctl": ["caller_memory.h"],
    "ext4_xattr_get": [
        "caller_memory.h",
        "xattr_value.h",
    ],
    "fstatfs": ["caller_memory.h"],
    "getxattr": [
        "caller_memory.h",
        "xattr_value.h",
    ],
    "ioctl": ["caller_memory.h"],
    "ns_get_name": ["caller_memory.h"],
    "proc_ns_readlink": ["caller_memory.h"],
    "proc_pid_readlink": ["caller_memory.h"],
    "statx": ["caller_memory.h"],
    "vfs_readlink": ["caller_memory.h"],
    "xfs_file_ioctl": ["caller_memory.h"],
    "xfs_vn_getattr": ["caller_memory.h"],
}

# The functions whose claims are compiled and proven for the first and the last
# release alone. Each release between is owed (DESIGN.md, section 11).
AT_THE_ENDS = [
    "bad_inode_readlink",
    "btrfs_dir_file_operations",
    "btrfs_file_operations",
    "btrfs_getattr",
    "btrfs_ioctl",
    "cap_inode_getsecurity",
    "do_get_acl",
    "ext4_dir_operations",
    "ext4_file_operations",
    "ext4_getattr",
    "ext4_ioctl",
    "ext4_xattr_get",
    "fstatfs",
    "getdents64",
    "getxattr",
    "ioctl",
    "ns_get_name",
    "proc_ns_readlink",
    "proc_pid_readlink",
    "statx",
    "vfs_readlink",
    "xfs_file_ioctl",
    "xfs_file_operations",
    "xfs_vn_getattr",
]
