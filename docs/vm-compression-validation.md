# Compressed paging qualification {#vm_compression_validation}

Compression is enabled by default. [Owned pages and residency](vm-pages.md) describes the
contracts; [runtime tuning](runtime-tuning.md) lists controls and counter units.
Disk swap and alternative codecs are future work.

## Functional coverage

The host codec/store tests use ASan/UBSan and compare both encode/decode directions
against the system liblz4.

Bootstrap VM tests exercise alias-allocation failure, exact reversible-page
recovery, COW and token fork, pins, permissions, failed restoration, concurrent
faults, unmap/remap, shared extent epochs and private-file truncation. A 300-alias
case checks bounded isolation cursors and deferred alias retirement. Architectural
CET page-table splits are accounted separately from reversible allocations.

The real disk-installed `sdk-compression` program runs two hot-reader threads
while repeatedly withdrawing mappings, forks with nonresident contents, changes
child data and verifies the parent's original bytes. It exercises normal CPL3
faults and libc, rather than an internal-only restoration path.

`test-compression-pressure` fills and verifies a 300-MiB working set in a 256-MiB
VM: fifteen pages per sixteen have LZ4-friendly patterns; the remaining pages
contain pseudorandom, poorly compressible data. It checks process v4 paged-byte
accounting and positive net pool savings, then disables new pool admission and
verifies child OOM/SIGKILL, wait and parent recovery.
The fixture checks that the worker ceiling equals the online CPU count and
starts one reader per vCPU, verifying disjoint parts of the full working set
concurrently. The same runs verify the pool-disabled OOM recovery.

Useful reproduction commands, run VM targets sequentially:

```sh
make -j32 test docs
make -j32 test-compression-tsan
make -j32 test-userspace
make -j32 test-sdk
make -j32 test-sdk-uefi
make -j32 test-compression-pressure
make -j32 test-compression-pressure COMPRESSION_TEST_CPUS=12
make -j32 test-compression-pressure BUILD_DIR=build/compression-lto \
    USER_LTO=1 KERNEL_LTO=1
```

For service tests use the [host-specific wait profiles](synchronization.md#testing-hardware-waits).

## Transparent page policy

`make -j32 benchmark-vm` rotates six combinations of large faults, small
folios, background promotion and explicit hints. A second pass measures
lateness against 1 kHz absolute deadlines with two competing workers
touching and discarding 32 MiB allocations. The guest verifies the data,
fork isolation and sparse allocation behavior before shutdown.
