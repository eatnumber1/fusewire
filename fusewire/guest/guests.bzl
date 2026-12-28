# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""ring_guest_test, loop_guest_test: tests in a guest with each kernel."""

load("@bedrock//test/env:kernel.bzl", "KERNEL_RELEASES")
load("@bedrock//test/qemu:guest_tables.bzl", "guest_tables")
load("@fsgauntlet//test/qemu:guest_filesystem.bzl", "guest_filesystem")
load("@fsgauntlet//test/qemu:qemu_cc_test.bzl", "qemu_cc_test")

# The kernels that have FUSE over io_uring: the name of each in bedrock
# (//test/env:kernel_NAME), and what the name of a test on it ends in.
_KERNELS = {
    "6_18": "",
    "latest": "_latest",
}

# The kernels of the loop on /dev/fuse, which needs no io_uring.
_LOOP_KERNELS = _KERNELS | {"6_12": "_6_12"}

# The series of those, as in //fusewire:loop_cases.txt.
LOOP_SERIES = sorted([
    ".".join(KERNEL_RELEASES[name].split(".")[:2])
    for name in _LOOP_KERNELS
])

# As in //kernel/facts:guests.bzl, but with the mean for the median. Measured
# here on 4 CPUs without KVM, on both kernels.
_LIMITS = {
    "held_nodes_test": ("short", 5, 6.6, 11.1, "2026-12-28", "asan"),
    "ring_connection_test": ("short", 5, 6.6, 7.0, "2026-12-27", "asan"),
}

# The same, with the median, and measured in dircachefs but for caller_test.
_LOOP_LIMITS = {
    "caller_test": ("short", 5, 6.0, 7.4, "2026-12-28", "plain"),
    "fuse_request_channel_test": ("short", 131, 3.6, 9.8, "2026-12-19", "plain"),
    "fuse_request_test": ("short", 132, 3.95, 10.8, "2026-12-19", "plain"),
    "session_loop_test": ("short", 102, 4.0, 14.1, "2026-12-19", "plain"),
}

# The tests serve FUSE themselves. guest_filesystem wants a daemon all the same,
# which nothing builds.
_NO_DAEMON = guest_filesystem(
    name = "none",
    daemons = {"plain": "//fusewire/guest:no_daemon"},
    tables = guest_tables(limits = {
        "//fusewire/guest:" + name + suffix: limit
        for name, limit in (_LIMITS | _LOOP_LIMITS).items()
        for suffix in _LOOP_KERNELS.values()
    }),
)

def _guest_tests(name, kernels, **kwargs):
    for kernel, suffix in kernels.items():
        qemu_cc_test(
            name = name + suffix,
            fs = _NO_DAEMON,
            kernel = "@bedrock//test/env:kernel_" + kernel,
            kernel_series = "a guest test here declares its kernels itself",
            **kwargs
        )

def ring_guest_test(name, **kwargs):
    """Declares `name` on Linux 6.18 and `name`_latest.

    Args:
        name: of the test on 6.18. It has a row in _LIMITS.
        **kwargs: the arguments of fsgauntlet's qemu_cc_test.
    """
    _guest_tests(name, _KERNELS, **kwargs)

def loop_guest_test(name, **kwargs):
    """Declares `name` on Linux 6.18, `name`_6_12 and `name`_latest.

    Args:
        name: of the test on 6.18. It has a row in _LOOP_LIMITS.
        **kwargs: the arguments of fsgauntlet's qemu_cc_test.
    """
    _guest_tests(name, _LOOP_KERNELS, **kwargs)
