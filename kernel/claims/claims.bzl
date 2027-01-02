# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""claimed_source and row_spec: what a proof about a kernel's source reads."""

load("@bazel_skylib//rules:write_file.bzl", "write_file")
load("@bedrock//tools:run_program.bzl", "run_program")

def claimed_source(name, bundle, source, claims, headers = []):
    """A source of a kernel with claims about it, `NAME.ll`, as LLVM's text.

    Args:
      name: the target.
      bundle: of a kernel (//kernel/rows:rows.bzl).
      source: its source, such as `fs/fuse/dev.c`.
      claims: a file of C that includes the source and is compiled beside it, as
        the kernel's own build compiles that (unit.h).
      headers: files that the claims include by their names.
    """
    run_program(
        name = name,
        testonly = True,
        srcs = [
            bundle,
            claims,
        ] + headers,
        outs = [name + ".ll"],
        arguments = [
            "$(execpath %s)" % bundle,
            source,
            "$(execpath %s)" % claims,
            "$(execpath @llvm_release//:bin/clang)",
            "$(execpath :%s.ll)" % name,
        ] + ["$(execpath %s)" % header for header in headers],
        program = "//kernel/claims:compile",
        tools = [
            "@llvm_release//:bin/clang",
            "@llvm_release//:clang_cfg",
            "@llvm_release//:include",
            "@llvm_release//:lib",
        ],
    )

def row_spec(name, claim, lines):
    """The specification `NAME.txt` of `claim`, a ROW of the claims.

    Args:
      name: the target.
      claim: the function that is always true.
      lines: what else the proof has, with {claim} for it.
    """
    write_file(
        name = name,
        testonly = True,
        out = name + ".txt",
        content = ["true " + claim] +
                  [line.format(claim = claim) for line in lines] + [""],
    )

def is_resend_mended(release):
    """Whether `release` has ed9c881f3b49: from 6.18.51, 7.2.3 and 7.3 on."""
    parts = [int(part) for part in release.split(".")]
    series, patch = parts[:2], (parts + [0])[2]
    return (series >= [7, 3] or
            (series == [7, 2] and patch >= 3) or
            (series == [6, 18] and patch >= 51))
