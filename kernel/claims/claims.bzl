# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""claimed_source: what a proof about a kernel's source reads."""

load("@bedrock//tools:run_program.bzl", "run_program")

def claimed_source(name, bundle, source, claims):
    """A source of a kernel with claims about it, `NAME.ll`, as LLVM's text.

    Args:
      name: the target.
      bundle: of a kernel (//kernel/rows:rows.bzl).
      source: its source, such as `fs/fuse/dev.c`.
      claims: a file of C that includes the source and is compiled beside it, as
        the kernel's own build compiles that (unit.h).
    """
    run_program(
        name = name,
        testonly = True,
        srcs = [
            bundle,
            claims,
        ],
        outs = [name + ".ll"],
        arguments = [
            "$(execpath %s)" % bundle,
            source,
            "$(execpath %s)" % claims,
            "$(execpath @llvm_release//:bin/clang)",
            "$(execpath :%s.ll)" % name,
        ],
        program = "//kernel/claims:compile",
        tools = [
            "@llvm_release//:bin/clang",
            "@llvm_release//:clang_cfg",
            "@llvm_release//:include",
            "@llvm_release//:lib",
        ],
    )
