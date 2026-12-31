# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""kernel_facts_test: a test of what a kernel does, in a guest with each."""

load("@bedrock//test/env:kernel.bzl", "KERNEL_RELEASES")
load("@bedrock//test/qemu:guest_tables.bzl", "guest_tables")
load("@fsgauntlet//test/qemu:guest_filesystem.bzl", "guest_filesystem")
load("@fsgauntlet//test/qemu:qemu_cc_test.bzl", "qemu_cc_test")

# The name of each kernel in bedrock (//test/env:kernel_NAME), and what the
# name of a test on it ends in.
_KERNELS = {
    "6_18": "",
    "6_12": "_6_12",
    "latest": "_latest",
}

# The timeout class of each test and what it was measured by, as a row of
# bedrock's GUEST_LIMITS (test/qemu/guest_limits.bzl there): class, runs,
# median and longest in seconds, date and build. A row serves the test on every
# kernel, so it is that of the slowest. Measured in dircachefs.
_LIMITS = {
    "kernel_facts_fuse_cache_test": ("short", 5, 4.5, 7.4, "2026-12-26", "plain"),
    "kernel_facts_fuse_checks_test": ("short", 5, 6.1, 13.3, "2026-12-25", "plain"),
    "kernel_facts_fuse_handles_test": ("short", 6, 5, 6, "2026-12-25", "plain"),
    "kernel_facts_fuse_init_test": ("short", 5, 7, 8, "2026-12-21", "plain"),
    "kernel_facts_fuse_replies_test": ("short", 5, 4.2, 5.7, "2026-12-26", "asan"),
    "kernel_facts_fuse_requests_test": ("moderate", 5, 18, 29.9, "2026-12-24", "plain"),
    "kernel_facts_fuse_stacked_test": ("moderate", 5, 19.4, 21.1, "2026-12-26", "plain"),
    "kernel_facts_fuse_watch_test": ("short", 5, 4.6, 7.9, "2026-12-30", "plain"),
    "kernel_facts_fusectl_test": ("moderate", 20, 23.5, 60, "2026-12-21", "coverage"),
}

# The series of the kernels, as in //kernel:fact_cases.txt.
FACT_KERNELS = sorted([
    ".".join(KERNEL_RELEASES[name].split(".")[:2])
    for name in _KERNELS
])

# The tests mount FUSE themselves.
_NO_DAEMON = guest_filesystem(
    name = "none",
    daemons = {},
    tables = guest_tables(limits = {
        "//kernel/facts:" + name + suffix: limit
        for name, limit in _LIMITS.items()
        for suffix in _KERNELS.values()
    } | {
        "//kernel/facts:kernel_facts_fuse_stacked_test_uml": _LIMITS["kernel_facts_fuse_stacked_test"],
    }),
)

def kernel_facts_test(name, expected_skips_by_kernel = {}, time_travel_disks = None, **kwargs):
    """Declares the default guest, `name`_6_12 and `name`_latest.

    Args:
        name: of the test on 6.18. It has a row in _LIMITS.
        expected_skips_by_kernel: qemu_cc_test's expected_skips on a kernel, by
            the kernel's name.
        time_travel_disks: run 6.18 as name_uml with these virtio disks
            and an external clock. The other kernels keep their QEMU disks.
        **kwargs: the arguments of fsgauntlet's qemu_cc_test.
    """
    for kernel, suffix in _KERNELS.items():
        guest = dict(kwargs)
        if kernel == "6_18" and time_travel_disks != None:
            guest.update(
                disks = time_travel_disks,
                time_travel = "ext",
                uml = True,
                uml_sanitizers = True,
            )
        else:
            guest["kernel"] = "@bedrock//test/env:kernel_" + kernel
        qemu_cc_test(
            name = name + suffix,
            fs = _NO_DAEMON,
            expected_skips = expected_skips_by_kernel.get(kernel, {}),
            kernel_series = "a kernel facts test declares its kernels itself",
            **guest
        )
