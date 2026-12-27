# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""kernel_facts_test: a test of what a kernel does, in a guest with each."""

load("@fsgauntlet//test/qemu:guest_filesystem.bzl", "guest_filesystem")
load("@fsgauntlet//test/qemu:qemu_cc_test.bzl", "qemu_cc_test")

# The name of each kernel in fsgauntlet (//test/env:kernel_NAME), and what the
# name of a test on it ends in.
_KERNELS = {
    "6_18": "",
    "6_12": "_6_12",
    "latest": "_latest",
}

# The timeout class of each test and what it was measured by, as a row of
# fsgauntlet's GUEST_LIMITS (test/qemu/guest_limits.bzl there): class, runs,
# median and longest in seconds, date and build. A row serves the test on every
# kernel, so it is that of the slowest. Measured in dircachefs.
_LIMITS = {
    "kernel_facts_fuse_cache_test": ("short", 5, 4.5, 7.4, "2026-12-26", "plain"),
    "kernel_facts_fuse_checks_test": ("short", 5, 6.1, 13.3, "2026-12-25", "plain"),
    "kernel_facts_fuse_init_test": ("short", 5, 7, 8, "2026-12-21", "plain"),
    "kernel_facts_fuse_replies_test": ("short", 5, 4.2, 5.7, "2026-12-26", "asan"),
    "kernel_facts_fuse_requests_test": ("moderate", 5, 18, 29.9, "2026-12-24", "plain"),
}

# The tests mount FUSE themselves. guest_filesystem wants a daemon all the same;
# qemu_cc_test puts it in a guest only with `dcfs = True`, so nothing builds it.
_NO_DAEMON = guest_filesystem(
    name = "none",
    daemons = {"plain": "//kernel/facts:no_daemon"},
    limits = {
        "//kernel/facts:" + name + suffix: limit
        for name, limit in _LIMITS.items()
        for suffix in _KERNELS.values()
    },
)

def kernel_facts_test(name, **kwargs):
    """Declares `name` on Linux 6.18, `name`_6_12 and `name`_latest.

    Args:
        name: of the test on 6.18. It has a row in _LIMITS.
        **kwargs: the arguments of fsgauntlet's qemu_cc_test.
    """
    for kernel, suffix in _KERNELS.items():
        qemu_cc_test(
            name = name + suffix,
            fs = _NO_DAEMON,
            kernel = "@fsgauntlet//test/env:kernel_" + kernel,
            kernel_series = "a kernel facts test declares its kernels itself",
            **kwargs
        )
