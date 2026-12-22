# Storage-only measurements

See [ext4 testing](ext4-validation.md) for crash recovery and compatibility.
Use `man fsbench` in the guest to check the available modes.

`fsbench NEW_FILE MiB` takes a positive size in MiB. It creates a fresh file,
writes a deterministic offset-dependent pattern in 64 KiB calls, calls
`fsync` and verifies every byte twice. It syncs the parent directory after
namespace changes and the file after truncate, outside the operation timings.
Each 512-byte record ends with its absolute 64-bit byte offset, masked
along with the payload on overwrite. This detects swapped sectors and
offset wrap. Regenerate files made before these tags when using `read`.
Failed runs leave the output in place for diagnosis.

| Optional mode | Work measured |
| --- | --- |
| `read` | Open an existing pattern file for two verification passes. |
| `overwrite` or `profile` | Overwrite with a different pattern, sync and verify again. Profiling adds CPU breakdowns and an unverified third read per phase. |
| `remove`, `orphan` or `truncate` | Reclaim through unlink, final close or shrinking to zero. |
| `mixed` | Random page writes and reads, mapped access, synchronized appends, metadata operations and alternating mapped stores with `pwrite` on the same file. |
| `parallel N` or `parallel-sync N` | Run N streams with a shared start gate. The latter syncs each 4 KiB write. The direct command takes MiB **per stream**. |

Sequential I/O uses signed 64-bit file offsets. Mixed and parallel-sync
workloads also use 32-bit page indices. Choose sizes that fit the guest
volume and host scratch space. Worker creation respects the process limit.
Existing files are never opened for modification.

`write_ns` includes pattern generation.
`durable_ns` includes final fsync. `read_verify_ns` includes validation CPU time.
Pass numbers do not assert cold/warm residency. Small cache-resident cases and
files larger than cache must be distinguished when interpreting results.

## Running the storage benchmark

`make -j32 benchmark-storage IOMMU_TEST_VENDOR=amd` uses disposable ext4 root
images, two sequential 8-MiB files, three paired read-only runs on those files,
a 2-MiB create/overwrite case, two concurrent
2-MiB files, exact offline readback and e2fsck. The 9950X
fixture pins vCPUs 1/2 and helpers 0/8/16/24. Check the topology before
reusing these numbers on another host. Run without concurrent builds/stress or other performance VMs. Override
`STORAGE_BENCH_OUTPUT` to preserve each result.

For the [ext4 matrix](ext4-validation.md), set `ROOT_OPTIONS` to choose a
data mode or `ROOT_FS=ext2` to compare the older filesystem. For a matching
Linux guest, select both the image format and the Linux filesystem driver.
Set `STORAGE_PEER_DATA` to `ordered`, `writeback` or `journal`. FreeBSD uses ext2.

The Linux comparison and `test-ext4-linux` build an initramfs locally.
Install a static `/bin/busybox`, `cpio`, `modprobe` and the decompressor
for the guest's modules. The benchmark also links the host C++ runtime
statically. The default kernel is `/boot/vmlinuz-$(uname -r)`. The current
user needs read access to this file and its modules. Use
`STORAGE_PEER_KERNEL=/path/to/vmlinuz-VERSION` to select another build.
The filename supplies the module version. If serial, AHCI, SCSI disk,
NVMe and ext4 support are all built in, `STORAGE_PEER_BUILTIN=1` skips
module discovery. Linux must support fast commits for the replay test.

```sh
make -j32 benchmark-storage-linux STORAGE_PEER_FORMAT=ext4 STORAGE_PEER_FS=ext4 \
  STORAGE_PEER_DATA=ordered STORAGE_BENCH_TRANSPORT=nvme STORAGE_BENCH_LARGE=512
```

| Setting | Workload |
| --- | --- |
| `STORAGE_BENCH_MIXED=1` | Include random, mapped, metadata and synchronization workloads. |
| `STORAGE_BENCH_STREAMS=N` | Divide `STORAGE_BENCH_LARGE` MiB evenly across N concurrent streams. |
| `STORAGE_BENCH_SYNC4K=1` | Sync each 4 KiB edit in the concurrent stream test. |
| `STORAGE_BENCH_VOLUME_MIB=N` | Set a common minimum filesystem size on both guests. Compare the reported block counts and journal sizes. Small fast logs require more frequent full commits. |
| `STORAGE_BENCH_MEMORY_MIB=N` | Override guest RAM. Use small values only for deliberate pressure. |
| `STORAGE_BENCH_PREALLOC=1` | Back guest RAM at launch to exclude host first-touch cost. |

`STORAGE_BENCH_TRANSPORT=nvme`
selects NVMe and passes the matching root-transport selection to the image build.
`STORAGE_BENCH_LARGE=160` adds a 160-MiB file and expands the disposable
root image, exercising allocation beyond one block group. The builder sizes
the volume from the installed payload and the simultaneous working set.
Serial, launch commands, affinity verification, image hashes and offline checks
remain under the output directory. No external network or host block device is
used by fsbench.

`cache::counters()` exposes monotonic hit/miss/fill/fill-error, page-write,
durability-fence, reclaim and admission-pressure counters to kernel diagnostics.
Samples are relaxed and require quiescent boundaries for exact deltas; these are
cache callbacks, not hardware command counts or a stable userspace ABI.
`ext2::Mutator::diagnostics()` reports allocation groups/bits examined, attempted staged
metadata/data page writes and edit fences under the existing mutation serialization.
The counters distinguish repeated allocation scans from actual device latency.

The fixture snapshots cache counters through read-only QTest accesses with the
vCPUs stopped before/after the command sequence. It resolves the matching kernel
ELF symbol, rejects layout drift, and records `.cache.json` deltas. Counts include
shell/executable and background cache activity within that interval, not only the
benchmark's file bytes. No production syscall or counter-reset authority is added.
Ext2 allocation diagnostics still require kernel instrumentation/debugger access.
