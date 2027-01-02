# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""kernel_bundle and kernel_rows: the two actions that make a kernel's rows.

The first unpacks and configures the kernel, which takes most of the time, and
keeps what the analysis reads. The second is the analysis, so a change of the
extractor runs that alone."""

load("@bedrock//third_party/linux:linux.bzl", "linux_prepared_tree_run")
load("@bedrock//third_party/linux:releases.bzl", "linux_release", BEDROCK_RELEASES = "RELEASES")

# The stable releases that bedrock has, from fusewire's minimum on
# (fusewire/kernel_ring.h).
RELEASES = [
    release
    for release in BEDROCK_RELEASES
    if [int(part) for part in release.split(".")[:2]] >= [
        6,
        18,
    ]
]

# fs/fuse, and the files that user_memory_read.txt and reply_rules_read.txt name
# functions of. One that a kernel lacks is not in its bundle, and the analysis
# says so where it needs it.
WANTED = [
    "fs/backing-file.c",
    "fs/fuse",
    "fs/open.c",
    "fs/pipe.c",
    "fs/read_write.c",
    "fs/splice.c",
    "include/linux/io_uring/cmd.h",
    "include/linux/pipe_fs_i.h",
    "include/linux/uaccess.h",
    "include/linux/uio.h",
    "io_uring/rsrc.c",
    "io_uring/uring_cmd.c",
    "lib/iov_iter.c",
    "lib/usercopy.c",
]

# The sources outside fs/fuse that call its functions through its tables of
# operations, for the locks that they hold then
# (//kernel/extract:caller_locks.h): those of system calls, but for page faults
# and mounts. And those that call it back in a round of write-back, which has a
# reference to a file (//kernel/extract:references.h): fs/iomap/buffered-io.c
# does, with what is in iter.c, bio.c and ioend.c. Without it that is not
# derived, and the row says who is missing.
_CALLERS = [
    "fs/attr.c",
    "fs/exportfs/expfs.c",
    "fs/file_table.c",
    "fs/fs-writeback.c",
    "fs/inode.c",
    "fs/ioctl.c",
    "fs/iomap/buffered-io.c",
    "fs/locks.c",
    "fs/namei.c",
    "fs/open.c",
    "fs/pipe.c",
    "fs/posix_acl.c",
    "fs/read_write.c",
    "fs/readdir.c",
    "fs/splice.c",
    "fs/stat.c",
    "fs/statfs.c",
    "fs/super.c",
    "fs/sync.c",
    "fs/xattr.c",
    "mm/fadvise.c",
    "mm/filemap.c",
    "mm/page-writeback.c",
    "mm/readahead.c",
    "mm/truncate.c",
    "mm/util.c",
    "fs/file_attr.c",
    "fs/iomap/ioend.c",
    "fs/iomap/iter.c",
]

# The sources of what fs/fuse gives a part of a request
# (//kernel/extract:read_bodies.h). The first includes wait.c.
_BODIES = [
    "kernel/sched/build_utility.c",
    "lib/refcount.c",
]

# What else is read of what fs/fuse waits for outside
# (//kernel/extract:outside_waits.h).
_OUTSIDE = [
    "fs/backing-file.c",
    "fs/dcache.c",
    "mm/folio-compat.c",
]

# The other sources that //kernel/claims has claims about, or is to have: what a
# system call writes to its caller's memory. Most are of ext4, XFS, btrfs and
# /proc. And all of ext4, for who stores the operations of a file
# (//kernel/stores). The analysis does not read them. The claims are about
# x86_64, and other architectures are configured without some of these.
_CLAIMED = [
    "fs/bad_inode.c",
    "fs/btrfs/extent_io.c",
    "fs/btrfs/file.c",
    "fs/btrfs/inode.c",
    "fs/btrfs/ioctl.c",
    "fs/btrfs/xattr.c",
    "fs/ext4/",
    "fs/nsfs.c",
    "fs/proc/base.c",
    "fs/proc/namespaces.c",
    "fs/xfs/libxfs/xfs_attr.c",
    "fs/xfs/libxfs/xfs_attr_leaf.c",
    "fs/xfs/xfs_file.c",
    "fs/xfs/xfs_ioctl.c",
    "fs/xfs/xfs_iops.c",
    "fs/xfs/xfs_xattr.c",
]

def _callers(release):
    """_CALLERS, and what `release`, as 7.4.1, has of fs/iomap beside them."""
    since = [int(part) for part in release.split(".")[:2]]
    return _CALLERS + (["fs/iomap/bio.c"] if since >= [6, 19] else [])

# The sources of the security modules that //kernel/claims has claims about.
MODULES = [
    "security/apparmor/audit.c",
    "security/apparmor/capability.c",
    "security/apparmor/file.c",
    "security/apparmor/lib.c",
    "security/apparmor/lsm.c",
    "security/apparmor/task.c",
    "security/commoncap.c",
    "security/safesetid/lsm.c",
    "security/security.c",
    "security/selinux/hooks.c",
    "security/smack/smack_access.c",
    "security/smack/smack_lsm.c",
    "security/yama/yama_lsm.c",
]

def kernel_bundle(
        name,
        release,
        arch = "x86_64",
        config = None,
        sources = None,
        visibility = None):
    """What the analysis reads of a kernel (//kernel/extract:gather.h).

    Args:
      name: the target; the bundle is `NAME.bundle`.
      release: one of the RELEASES of @bedrock//third_party/linux:releases.bzl.
      arch: the architecture it is configured and compiled for.
      config: its .config, if that is not the release's.
      sources: what it has, if that is not what the analysis reads.
      visibility: of the target.
    """
    source = linux_release(release, arch)
    linux_prepared_tree_run(
        name = name,
        testonly = True,
        arch = arch,
        out = name + ".bundle",
        command = [
            "{root}/$(execpath //kernel/extract:bundle)",
            "{src}",
            "{work}/build",
            "{work}/compile.log",
        ] + (WANTED if sources == None else []),
        compile_files = ([] if sources else ["fs/fuse/"]) + [
            c if c.endswith("/") else c.removesuffix(".c") + ".o"
            for c in sources or _callers(release) + _BODIES + _OUTSIDE +
                                (_CLAIMED if arch == "x86_64" else [])
        ],
        config = config or source.config,
        release_patch = source.patch,
        tarball = source.tarball,
        tools = ["//kernel/extract:bundle"],
        visibility = visibility,
    )

def _kernel_rows_impl(ctx):
    rows = ctx.actions.declare_file(ctx.label.name + ".txt")
    stats = ctx.actions.declare_file(ctx.label.name + ".stats")
    claims = ctx.actions.declare_directory(ctx.label.name + ".claims")
    args = ctx.actions.args()
    args.add(ctx.attr.kernel, format = "--kernel=%s")
    args.add_joined(
        _callers(ctx.attr.kernel),
        join_with = ",",
        format_joined = "--callers=%s",
    )
    args.add_joined(_BODIES, join_with = ",", format_joined = "--bodies=%s")
    args.add_joined(_OUTSIDE, join_with = ",", format_joined = "--outside=%s")
    inputs = {
        "bundle": ctx.file.bundle,
        "excluded": ctx.file.excluded,
        "read": ctx.file.read,
        "rules": ctx.file.rules,
        "unproved": ctx.file.unproved,
    }
    for flag, file in inputs.items():
        args.add(file, format = "--" + flag + "=%s")
    args.add(rows, format = "--out=%s")
    args.add(stats, format = "--stats=%s")
    args.add_all(
        [claims],
        expand_directories = False,
        format_each = "--claims=%s",
    )
    ctx.actions.run(
        arguments = [args],
        executable = ctx.file._tool,
        inputs = inputs.values(),
        mnemonic = "KernelRows",
        outputs = [rows, stats, claims],
        progress_message = "Analysing fs/fuse of %{label}",
    )
    return [
        DefaultInfo(files = depset([rows])),
        OutputGroupInfo(claims = depset([claims]), stats = depset([stats])),
    ]

kernel_rows = rule(
    implementation = _kernel_rows_impl,
    attrs = {
        "bundle": attr.label(allow_single_file = True, mandatory = True),
        "excluded": attr.label(
            allow_single_file = True,
            default = "//kernel/extract:excluded.txt",
        ),
        "kernel": attr.string(mandatory = True),
        "read": attr.label(
            allow_single_file = True,
            default = "//kernel/extract:user_memory_read.txt",
        ),
        "rules": attr.label(
            allow_single_file = True,
            default = "//kernel/extract:reply_rules_read.txt",
        ),
        "unproved": attr.label(
            allow_single_file = True,
            default = "//kernel/extract:end_unproved.txt",
        ),
        # A tool of the exec configuration, so that it runs on the executor
        # whatever the target; with the asserts of LLVM on in every build mode.
        "_tool": attr.label(
            allow_single_file = True,
            cfg = "exec",
            default = "//kernel/extract:fuse_extract_asserted",
        ),
    },
    doc = "The rows of one kernel, `NAME.txt`, facts of the run, " +
          "`NAME.stats` (the output group `stats`), and claims about its " +
          "source that prove rows, in the directory `NAME.claims` (the " +
          "output group `claims`).",
)
