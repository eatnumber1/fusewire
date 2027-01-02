# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# The build of libfuse and of its fastest example, over the source of a
# release. The registry has a module of libfuse, but that runs commands in the
# host's shell and leaves the examples out.
load("@bazel_skylib//rules:write_file.bzl", "write_file")
load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library")

# As the release's own build has it. Without -fno-sanitize a mistake of libfuse's
# would end the example in our sanitized builds.
COPTS = [
    "-fno-sanitize=all",
    "-fno-strict-aliasing",
    "-w",
]

# What the release's own build finds out about glibc and Linux 6.18, and writes
# to these two files.
write_file(
    name = "fuse_config",
    out = "config/fuse_config.h",
    content = ["#pragma once"] + [
        "#define HAVE_" + name
        for name in [
            "CLOSE_RANGE",
            "COPY_FILE_RANGE",
            "FALLOCATE",
            "FDATASYNC",
            "FORK",
            "FSTATAT",
            "ICONV",
            "LINUX_LIMITS_H",
            "OPENAT",
            "PIPE2",
            "POSIX_FALLOCATE",
            "PTHREAD_SETNAME_NP",
            "READLINKAT",
            "SETXATTR",
            "SPLICE",
            "STATX",
            "STRUCT_STAT_ST_ATIM",
            "SYS_XATTR_H",
            "URING",
            "UTIMENSAT",
            "VMSPLICE",
        ]
    ] + [
        "#define PACKAGE_VERSION \"3.18.3\"",
        "",
    ],
)

write_file(
    name = "libfuse_config",
    out = "config/libfuse_config.h",
    content = [
        "#pragma once",
        "#define FUSE_MAJOR_VERSION 3",
        "#define FUSE_MINOR_VERSION 18",
        "#define FUSE_HOTFIX_VERSION 3",
        "#define FUSE_RC_VERSION",
        "",
    ],
)

cc_library(
    name = "libfuse",
    srcs = [
        "lib/buffer.c",
        "lib/compat.c",
        "lib/cuse_lowlevel.c",
        "lib/fuse.c",
        "lib/fuse_i.h",
        "lib/fuse_log.c",
        "lib/fuse_loop.c",
        "lib/fuse_loop_mt.c",
        "lib/fuse_lowlevel.c",
        "lib/fuse_misc.h",
        "lib/fuse_opt.c",
        "lib/fuse_signals.c",
        "lib/fuse_uring.c",
        "lib/fuse_uring_i.h",
        "lib/helper.c",
        "lib/modules/iconv.c",
        "lib/modules/subdir.c",
        "lib/mount.c",
        "lib/mount_util.c",
        "lib/mount_util.h",
        "lib/util.c",
        "lib/util.h",
    ],
    hdrs = glob(["include/*.h"]) + [
        "config/fuse_config.h",
        "config/libfuse_config.h",
    ],
    copts = COPTS,
    # The example needs it as well: without it, neither reads fuse_config.h, and
    # the example has no extended attributes. The kernel then stops to ask for
    # them before each write.
    defines = ["HAVE_LIBFUSE_PRIVATE_CONFIG_H"],
    includes = [
        "config",
        "include",
    ],
    local_defines = [
        "_REENTRANT",
        "FUSE_USE_VERSION=317",
        'FUSERMOUNT_DIR=\\"/usr/bin\\"',
    ],
    deps = [
        "@liburing//:uring",
        "@numactl//:numa",
    ],
)

cc_binary(
    name = "passthrough_hp",
    srcs = [
        "example/cxxopts.hpp",
        "example/passthrough_helpers.h",
        "example/passthrough_hp.cc",
    ],
    copts = COPTS + [
        # It throws and catches (cxxopts).
        "-fexceptions",
        # Two headers that it needs and that only libstdc++ includes for it.
        "-include",
        "algorithm",
        "-include",
        "functional",
    ],
    # It ends its threads with pthread_cancel, for which glibc loads
    # libgcc_s.so.1 if it is not linked statically, and a guest has none. The
    # sanitizers cannot be linked statically.
    features = select({
        "@bedrock//tools/build_settings:asan_build": [],
        "@bedrock//tools/build_settings:msan_build": [],
        "@bedrock//tools/build_settings:tsan_build": [],
        "@bedrock//tools/build_settings:ubsan_build": [],
        "//conditions:default": ["fully_static_link"],
    }),
    visibility = ["//visibility:public"],
    deps = [":libfuse"],
)
