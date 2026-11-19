"""Size native build guests independently of host Make and two-CPU benchmarks."""
import os


def default_jobs():
    return min(24, len(os.sched_getaffinity(0)))


def bootstrap_memory_mib(jobs):
    host_mib = os.sysconf('SC_PHYS_PAGES') * os.sysconf('SC_PAGE_SIZE') // (1024 * 1024)
    return min(32768, max(2048, jobs * 1536), host_mib // 2)
