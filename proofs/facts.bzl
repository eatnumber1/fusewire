# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Facts about the kernel's side of /dev/fuse, for the proofs.

A fact is a header that table_header_gen writes from kernel/extract/table.txt,
so that no proof has a person's word for what a kernel does. What is in it has a
name that says of which kernels it is:

  ...AnyKernel    what one or more of them may do: for a proof that holds
                  whichever of them does it
  ...EveryKernel  what each of them does: for a proof that rests on it
"""

load("@bazel_skylib//rules:run_binary.bzl", "run_binary")
load("@bedrock//bedrock/proof:rests_on.bzl", "rests_on", "stand_in")
load("@rules_cc//cc:defs.bzl", "cc_library")

TABLE = "//kernel/extract:table.txt"

def _header(name, kind, table, out):
    run_binary(
        name = name,
        srcs = [table],
        outs = [out],
        args = [
            kind,
            "$(location %s)" % table,
            "$(location %s)" % out,
        ],
        tool = ":table_header_gen",
    )

def kernel_fact(name, kind, deps, owed = None, proved_by = None):
    """NAME.h and its library NAME_lib, and NAME_rests_on.txt: what it rests on.

    `kind` is the argument of table_header_gen. `proved_by` is the test that
    proves the rows of the kernel's code. Without one the fact is `owed`: the
    gaps of the extractor that lie under its rows, by their ids.
    """
    _header(name, kind, TABLE, name + ".h")
    cc_library(
        name = name + "_lib",
        hdrs = [":" + name],
        deps = deps,
    )
    rests_on(
        name = name + "_rests_on",
        stand_ins = [stand_in(
            library = ":" + name + "_lib",
            proved_by = proved_by,
            trusted = "owed: " + owed if owed else None,
        )],
        stubs = [],
    )

def wrong_fact(name, fact, kind, plant_table, deps):
    """NAME_lib: the header of `fact`, under its name, of a table made wrong.

    `plant_table` is the target of a copy of the table with a row changed.
    """
    _header(name, kind, plant_table, "%s/proofs/%s.h" % (name, fact))
    cc_library(
        name = name + "_lib",
        hdrs = [":" + name],
        strip_include_prefix = name,
        deps = deps,
    )
