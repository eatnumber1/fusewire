# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Facts about the kernel's side of /dev/fuse, for the proofs.

A fact is a header, or a module of constants for a model of //formal, that
table_header_gen writes from kernel/extract/table.txt, so that no proof has a
person's word for what a kernel does. Its kernels are the releases of x86-64 in
the table, and arm64 and mips where architectures.txt has them. The proof is of
fusewire as it is built for x86-64. What is in it has a name that says of which
kernels it is:

  ...AnyKernel    what one or more of them may do: for a proof that holds
                  whichever of them does it
  ...EveryKernel  what each of them does: for a proof that rests on it
"""

load("@bazel_skylib//rules:run_binary.bzl", "run_binary")
load("@bedrock//bedrock/proof:rests_on.bzl", "rests_on", "stand_in")
load("@bedrock//bedrock/proof:verdict_test.bzl", "plant_source")
load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

TABLE = "//kernel/extract:table.txt"

ARCHITECTURES = "//kernel/extract:architectures.txt"

ROW_GAPS = "//kernel/extract:row_gaps.txt"

def _header(name, kind, table, architectures, out, **kwargs):
    run_binary(
        name = name,
        srcs = [
            table,
            architectures,
        ],
        outs = [out],
        args = [
            kind,
            "$(location %s)" % table,
            "$(location %s)" % architectures,
            "$(location %s)" % out,
        ],
        tool = "//proofs:table_header_gen",
        **kwargs
    )

def _text(owed):
    return "owed: " + ", ".join(["%s (%s)" % gap for gap in owed.items()])

def _gaps_test(name, kind, owed, not_owed):
    """NAME_gaps_test: each gap of the rows that the fact reads is in one."""
    for gap, reason in owed.items() + not_owed.items():
        if not reason:
            fail("%s: %s has no words" % (name, gap))
    cc_test(
        name = name + "_gaps_test",
        size = "small",
        timeout = "short",
        srcs = ["//proofs:fact_says_its_gaps_test.cc"],
        args = [
            "--FACT=" + name,
            "--KIND=" + kind,
            "--OWED=" + ",".join(owed.keys()),
            "--NOT_OWED=" + ",".join(not_owed.keys()),
            "--GAPS=$(rootpath %s)" % ROW_GAPS,
        ],
        data = [ROW_GAPS],
        deps = [
            "//fusewire/testonly:test_arguments",
            "//fusewire/testonly:test_arguments_main",
            "//kernel/extract:row_gaps_lib",
            "//proofs:fact_gaps",
            "@absl//absl/strings",
            "@bedrock//bedrock/testonly:assert_ok_and_assign",
            "@bedrock//bedrock/testonly:files",
            "@googletest//:gtest",
        ],
    )

def kernel_fact(
        name,
        kind,
        deps,
        owed,
        not_owed,
        visibility = None):
    """NAME.h and its library NAME_lib, and NAME_rests_on.txt: what it rests on.

    `kind` is the argument of table_header_gen. `owed` has what nothing shows of
    the rows that the fact reads and that it rests on, by the ids of the gaps in
    the extractor's ledger, or of that ledger's other lists, each with its
    words.
    `not_owed` has the gaps of those rows that do not matter to it, each with
    the reason. NAME_gaps_test checks that no gap is missing.
    """
    _header(name, kind, TABLE, ARCHITECTURES, name + ".h")
    cc_library(
        name = name + "_lib",
        hdrs = [":" + name],
        visibility = visibility,
        deps = deps,
    )
    rests_on(
        name = name + "_rests_on",
        stand_ins = [stand_in(
            library = ":" + name + "_lib",
            trusted = _text(owed),
        )],
        stubs = [],
    )
    _gaps_test(name, kind, owed, not_owed)

def model_fact(name, kind, owed, not_owed, visibility):
    """NAME.tla, a module of constants for a model, and NAME_rests_on.txt.

    `kind`, `owed` and `not_owed` are as in `kernel_fact`.
    """
    _header(
        name,
        kind,
        TABLE,
        ARCHITECTURES,
        name + ".tla",
        visibility = visibility,
    )
    rests_on(
        name = name + "_rests_on",
        stand_ins = [stand_in(
            library = ":" + name,
            trusted = _text(owed),
        )],
        stubs = [],
    )
    _gaps_test(name, kind, owed, not_owed)

def wrong_model_fact(name, fact, kind, plant):
    """The module of `fact`, under its name, of the table made wrong.

    `plant` is the dict of substitutions in the table.
    """
    plant_source(
        name = name + "_table",
        src = TABLE,
        substitutions = plant,
    )
    _header(
        name,
        kind,
        ":" + name + "_table",
        ARCHITECTURES,
        "%s/%s.tla" % (name, fact),
    )

def wrong_fact(name, fact, kind, table, architectures, deps):
    """NAME_lib: the header of `fact`, under its name, of a file made wrong.

    `table` or `architectures` is a copy of the file with a row changed.
    """
    _header(name, kind, table, architectures, "%s/proofs/%s.h" % (name, fact))
    cc_library(
        name = name + "_lib",
        hdrs = [":" + name],
        strip_include_prefix = name,
        deps = deps,
    )
