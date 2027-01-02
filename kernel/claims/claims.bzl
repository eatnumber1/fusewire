# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""What a proof about a kernel's source reads: claimed_source and row_spec.

And lines of a specification that several have: gives_any, gives_and_keeps,
gives_no_memory, gives_no_memory_and_keeps and copies_nothing."""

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

def gives_no_memory(function):
    """What a proof takes for granted of `function`: GIVES_NO_MEMORY."""
    return [
        "requires %s %s_first" % (function, function),
        "trusted %s %s_then" % (function, function),
    ]

def gives_any(function):
    """That `function` may give anything, and changes nothing."""
    return ["trusted " + function, "changes_nothing " + function]

def gives_and_keeps(function):
    """gives_any, and that `function` ends no object that a proof knows of."""
    return gives_any(function) + ["frees_none " + function]

def gives_no_memory_and_keeps(function):
    """gives_no_memory, and that `function` ends no object, as above."""
    return gives_no_memory(function) + ["frees_none " + function]

def gives_length(function):
    """What a proof takes for granted of `function`, of XFS's args.

    It is one of xfs_value.h. The claims of OF_ARGS there show that, with that
    premise, of each function that it stands for. Owed by each of those: that it
    leaves the address of the args nowhere. xfs_da_state_alloc puts it into a
    state, which is freed before the search returns."""
    return gives_no_memory(function) + ["keeps_none " + function]

def copies_nothing(function):
    """What a proof takes for granted of `function`, which is given a kstat.

    Its own claim of COPIES_NOTHING shows that, with the same premise."""
    return [
        "requires %s is_apart" % function,
        "trusted %s %s_then" % (function, function),
    ]
