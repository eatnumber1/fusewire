<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Lines that no test can run

CI refuses a changed line or branch that no test runs, unless a row here has its
file, a part of its text and the reason. The text `(no coverage record)` stands
for a whole file that no measured program links. Write a `|` in a cell as `\|`.

## Exempt changed lines

| File | Text of the line | Reason |
|---|---|---|
| `kernel/claims/aa_audit.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/aa_capable.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/aa_check_perms.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/aa_may_ptrace.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/aa_path_perm.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/apparmor_hooks.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/bad_inode_readlink.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/btrfs_dir_file_operations.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/btrfs_file_operations.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/btrfs_getattr.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/btrfs_getxattr.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/btrfs_ioctl.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/btrfs_read_extent_buffer.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/cap_capable.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/cap_inode_getsecurity.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/compile_main.cc` | `ASSIGN_OR_RETURN(bedrock::ProgramRun run` | It returns where fork(2) fails, which no test can have. A clang that is missing or fails is tested |
| `kernel/claims/do_get_acl.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ext4_dir_operations.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ext4_file_operations.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ext4_getattr.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ext4_ioctl.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ext4_xattr_get.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ext4_xattr_hurd_get.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ext4_xattr_security_get.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ext4_xattr_trusted_get.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ext4_xattr_user_get.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/fstatfs.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/fuse_copy_out_args.c` | `(no coverage record)` | The kernel's clang compiles it, for proofs. No program of ours has it, so none can measure it |
| `kernel/claims/fuse_dev_do_write.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/fuse_dev_end_requests.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/fuse_file_io_release.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/fuse_file_put.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/fuse_uring_commit_fetch.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/getdents64.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/getxattr.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ioctl.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/ns_get_name.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/proc_ns_readlink.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/proc_pid_readlink.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/safesetid_hooks.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/security_hooks.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/security_inode_getsecurity.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/selinux_hooks.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/smack_allows.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/smack_hooks.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/statx.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/vfs_readlink.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/xfs_attr_get.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/xfs_attr_getvalue.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/xfs_file_ioctl.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/xfs_file_operations.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/xfs_vn_getattr.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/xfs_xattr_get.c` | `(no coverage record)` | As fuse_copy_out_args.c |
| `kernel/claims/yama_hooks.c` | `(no coverage record)` | As fuse_copy_out_args.c |
