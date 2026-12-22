# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Size native build guests independently of host Make and two-CPU benchmarks."""
import os
from qemu_platform import GUEST_MEMORY_MIB


def default_jobs():
    return min(24, len(os.sched_getaffinity(0)))


def bootstrap_memory_mib(jobs):
    host_mib = os.sysconf('SC_PHYS_PAGES') * os.sysconf('SC_PAGE_SIZE') // (1024 * 1024)
    return max(GUEST_MEMORY_MIB, min(32768, jobs * 1536, host_mib // 2))
