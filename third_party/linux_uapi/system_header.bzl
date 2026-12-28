# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""A header that is not ours, offered to the targets that depend on it as a
system header (-isystem), so that the compiler's warnings of ours do not
reach it. `cc_library`'s `includes` would add the directory as -I, and a
generated header's source directory does not exist (-Wmissing-include-dirs).

The header is in a module map, as a cc_library's are: a target with
layering_check may include it only if it depends on it directly."""

load("@rules_cc//cc:find_cc_toolchain.bzl", "find_cpp_toolchain", "use_cc_toolchain")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")

def _system_header_impl(ctx):
    header = ctx.file.hdr
    suffix = "/" + ctx.attr.include_as
    if not header.path.endswith(suffix):
        fail("%s does not end in %s" % (header.path, suffix))
    directory = header.path[:-len(suffix)]
    cc_toolchain = find_cpp_toolchain(ctx)
    compilation_context, _ = cc_common.compile(
        actions = ctx.actions,
        name = ctx.label.name,
        cc_toolchain = cc_toolchain,
        feature_configuration = cc_common.configure_features(
            ctx = ctx,
            cc_toolchain = cc_toolchain,
            requested_features = ctx.features,
            unsupported_features = ctx.disabled_features,
        ),
        public_hdrs = [header],
        system_includes = [directory],
    )
    return [
        DefaultInfo(files = depset([header])),
        CcInfo(compilation_context = compilation_context),
    ]

system_header = rule(
    implementation = _system_header_impl,
    attrs = {
        "hdr": attr.label(
            allow_single_file = [".h"],
            mandatory = True,
            doc = "The header, a file of the build's output tree.",
        ),
        "include_as": attr.string(
            mandatory = True,
            doc = "The name a source includes it by, e.g. linux/fuse.h.",
        ),
    },
    provides = [CcInfo],
    fragments = ["cpp"],
    toolchains = use_cc_toolchain(),
    doc = "A header found by -isystem, in the directory that `include_as` " +
          "is relative to.",
)
