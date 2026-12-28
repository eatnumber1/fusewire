# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""ring_guest_test: a test in a guest with each kernel."""

load("@bedrock//test/qemu:guest_tables.bzl", "guest_tables")
load("@fsgauntlet//test/qemu:guest_filesystem.bzl", "guest_filesystem")
load("@fsgauntlet//test/qemu:qemu_cc_test.bzl", "qemu_cc_test")

# The kernels that have FUSE over io_uring: the name of each in bedrock
# (//test/env:kernel_NAME), and what the name of a test on it ends in.
_KERNELS = {
    "6_14": "_6_14",
    "6_15": "_6_15",
    "6_16": "_6_16",
    "6_17": "_6_17",
    "6_18": "",
    "latest": "_latest",
}

# As in //kernel/facts:guests.bzl, but with the mean for the median. Measured
# here on 4 CPUs without KVM, on 6.18 and latest.
_LIMITS = {
    "caller_test": ("short", 5, 6.0, 7.4, "2026-12-28", "plain"),
    "held_nodes_test": ("short", 5, 6.6, 11.1, "2026-12-28", "asan"),
    "ring_connection_test": ("short", 5, 6.6, 7.0, "2026-12-27", "asan"),
}

# The tests serve FUSE themselves. guest_filesystem wants a daemon all the same,
# which nothing builds.
_NO_DAEMON = guest_filesystem(
    name = "none",
    daemons = {"plain": "//fusewire/guest:no_daemon"},
    tables = guest_tables(limits = {
        "//fusewire/guest:" + name + suffix: limit
        for name, limit in _LIMITS.items()
        for suffix in _KERNELS.values()
    }),
)

def ring_guest_test(name, **kwargs):
    """Declares `name` on Linux 6.18, and `name`_SUFFIX on _KERNELS' others.

    Args:
        name: of the test on 6.18. It has a row in _LIMITS.
        **kwargs: the arguments of fsgauntlet's qemu_cc_test.
    """
    for kernel, suffix in _KERNELS.items():
        qemu_cc_test(
            name = name + suffix,
            fs = _NO_DAEMON,
            kernel = "@bedrock//test/env:kernel_" + kernel,
            kernel_series = "a guest test here declares its kernels itself",
            **kwargs
        )
