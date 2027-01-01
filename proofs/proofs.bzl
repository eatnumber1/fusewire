# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""The proofs of the wire format: a target set per request shape, and canaries.

`proof_shape` makes, for one harness and its defines: a library of the harness,
its bitcode, the module crux-llvm reads, crux-llvm's output, and a test that is
green only if that output says "Valid" with every goal proved. `canary` does the
same with a copy of fusewire/fuse_wire.cc that has one planted break, and a test
that is green only if the tool finds it: a tool that stops finding things turns
the canary red. The rules and the stand-ins are bedrock's (bedrock/proof).
"""

load("@bedrock//bedrock/proof:bitcode.bzl", "NOT_BUILT_NATIVELY", "bitcode")
load("@bedrock//bedrock/proof:crux.bzl", "crux_module", "crux_run")
load("@bedrock//bedrock/proof:proved_test.bzl", "ERRNOS_NOT_INLINED", "EVERY_PROOF_STUBS", "entry_of")
load("@bedrock//bedrock/proof:verdict_test.bzl", "plant_source", "verdict_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load(":facts.bzl", "ARCHITECTURES", "TABLE", "wrong_fact")

# What fuse_wire.cc includes, and so each copy of it with a break.
_FUSE_WIRE_DEPS = [
    "//fusewire:fuse_wire",
    "//fusewire:linux_uapi_fuse",
    "@absl//absl/algorithm:container",
    "@absl//absl/status",
    "@absl//absl/status:status_macros",
    "@absl//absl/status:statusor",
    "@absl//absl/strings",
    "@absl//absl/time",
    "@absl//absl/types:optional_ref",
    "@bedrock//bedrock:span_of",
    "@bedrock//bedrock:status",
]

# The facts that each harness includes: a wrong one takes the right one's place.
_IN_EVERY_HARNESS = [
    "flag_words",
    "row_shapes",
    "zero_fields",
]

def _harness(
        name,
        source,
        defines,
        overrides,
        deps = [],
        keep = None,
        row_shapes = ":row_shapes_lib",
        zero_fields = ":zero_fields_lib",
        flag_words = ":flag_words_lib",
        errnos = False):
    cc_library(
        name = name + "_lib",
        srcs = [source],
        hdrs = ["harness_common.h"],
        local_defines = defines,
        deps = [
            "@bedrock//bedrock/proof:crucible",
            ":expectations",
            row_shapes,
            zero_fields,
            flag_words,
            "//fusewire:fuse_wire",
            "//fusewire:linux_uapi_fuse",
            "@bedrock//bedrock:span_of",
            "//fusewire:decoder_reference_lib",
            "@absl//absl/base:nullability",
            "@absl//absl/status:statusor",
        ] + deps,
    )
    bitcode(
        name = name + "_bc",
        dep = ":" + name + "_lib",
        overrides = [
            "@bedrock//bedrock/proof:stubs",
            "@bedrock//bedrock/proof:heap_stubs",
        ] + overrides,
        # Their copies go over those of bedrock's stubs.
        last = [":whole_copy_stubs"] +
               (["@bedrock//bedrock/proof:errno_stubs"] if errnos else []),
        only_needed = True,
    )
    crux_module(name + "_module", ":" + name + "_bc", extract = False)
    crux_run(name + "_crux", ":" + name + "_module", keep = keep)

def proof_shape(
        name,
        source,
        opcode = None,
        defines = [],
        vacuity = True,
        deps = [],
        errnos = False):
    """A shape proved: `source` for the opcode, one run, messages of any length.

    `opcode` is the FUSE_ name of the one opcode the shape proves: the harness
    gets it as OPCODE, so the name here and the harness's are one, and the
    completeness test of shapes_test.cc reads it; none for a shape of the
    header. Unless `vacuity` is false, two more runs of the harness, one with
    `check(false)` on the accepting side and one on the refusing side (of an
    answer's header: a success and an error), are
    tests that must find them: a proof with no message on a side is no proof.
    `errnos` is for code that makes a status of an errno (ErrnoToStatus), as in
    bedrock's proved_test.bzl.
    """
    all_defines = defines
    if opcode:
        all_defines = all_defines + ["OPCODE=" + opcode]
    _harness(name, source, all_defines, [], deps, errnos = errnos)
    verdict_test(name + "_proof_test", name, ["valid"])
    if vacuity:
        for side in ["accept", "refuse"]:
            vacuous = "%s_vacuity_%s" % (name, side)
            _harness(
                vacuous,
                source,
                all_defines + ["VACUITY_%s=1" % side.upper()],
                [],
                deps,
                errnos = errnos,
            )
            verdict_test(vacuous + "_test", vacuous, ["found", "vacuity-" + side])

def _kept(what):
    # crux prints its whole memory for each such find (crux_run's `keep`).
    return what if what in ["memory", "memory-store"] else None

def canary(
        name,
        shape_source,
        plant,
        src,
        defines = [],
        mode = "found",
        what = "",
        deps = []):
    """A shape's harness run over a fuse_wire.cc with one break planted.

    `plant` is the dict of substitutions in `src` (//fusewire:fuse_wire.cc). The
    test is green only if the tool disproves the check `what` names (the tag
    of a `check` of the harness, or text of the tool's output).
    """
    plant_source(
        name = name + "_plant",
        src = src,
        substitutions = plant,
    )
    cc_library(
        name = name + "_plant_lib",
        srcs = [":" + name + "_plant"],
        deps = _FUSE_WIRE_DEPS,
    )
    _harness(
        name,
        shape_source,
        defines,
        [":" + name + "_plant_lib"],
        deps,
        # A run that prints its whole memory for each find keeps the lines the
        # verdict reads (crux_run).
        keep = _kept(what),
    )
    verdict_test(
        name + "_canary_test",
        name,
        [mode] + ([what] if what else []),
    )

def _wrong_fact_lib(name, fact, kind, plant, src, deps):
    wrong = ":" + name + "_table"
    plant_source(
        name = name + "_table",
        src = src,
        substitutions = plant,
    )
    wrong_fact(
        name = name + "_fact",
        fact = fact,
        kind = kind,
        table = wrong if src == TABLE else TABLE,
        architectures = wrong if src == ARCHITECTURES else ARCHITECTURES,
        deps = deps,
    )
    return ":" + name + "_fact_lib"

def wrong_fact_canary(
        name,
        fact,
        kind,
        source,
        plant,
        what,
        deps,
        harness_deps = [],
        defines = [],
        errnos = False):
    """A proof with a wrong fact: the table with rows changed.

    `fact` and `kind` are as in facts.bzl, `deps` are of its header,
    `harness_deps` are what the harness needs beside the fact, `errnos` is as in
    `proof_shape`, and `plant` is the dict of substitutions in the table. The
    test is green only if the tool disproves the check `what` names: a proof
    that holds whatever the table says would rest on a person's word and not on
    the kernel's.
    """
    wrong = _wrong_fact_lib(name, fact, kind, plant, TABLE, deps)
    _harness(
        name,
        source,
        defines,
        [],
        deps = harness_deps + ([] if fact in _IN_EVERY_HARNESS else [wrong]),
        keep = _kept(what),
        row_shapes = wrong if fact == "row_shapes" else ":row_shapes_lib",
        zero_fields = wrong if fact == "zero_fields" else ":zero_fields_lib",
        flag_words = wrong if fact == "flag_words" else ":flag_words_lib",
        errnos = errnos,
    )
    verdict_test(name + "_canary_test", name, ["found", what])

def wrong_fact_proof_canary(
        name,
        fact,
        kind,
        source,
        test,
        plant,
        what,
        deps,
        harness_deps,
        strategy,
        src = TABLE):
    """`wrong_fact_canary` for the body of `test`, which a `proof` proves.

    `source`, `test` and `strategy` are as in bedrock's `proof`, here always
    with `errnos`, and `harness_deps` are its deps but for the fact. `src` is
    the file that `plant` changes: the table, or ARCHITECTURES.
    """
    wrong = _wrong_fact_lib(name, fact, kind, plant, src, deps)
    cc_library(
        name = name + "_lib",
        srcs = [source],
        local_defines = ["BEDROCK_PROOF"],
        deps = ["@bedrock//bedrock/proof:proved_test", wrong] + harness_deps,
        tags = NOT_BUILT_NATIVELY,
    )
    bitcode(
        name = name + "_bc",
        dep = ":" + name + "_lib",
        last = ["@bedrock//bedrock/proof:errno_stubs"],
        not_inlined = ERRNOS_NOT_INLINED,
        only_needed = True,
        overrides = EVERY_PROOF_STUBS,
    )
    crux_module(name + "_module", ":" + name + "_bc", extract = False)
    crux_run(
        name + "_crux",
        ":" + name + "_module",
        entry = entry_of(test),
        strategy = strategy,
    )
    verdict_test(name + "_canary_test", name, ["found", what])
