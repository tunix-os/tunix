# Runtime tuning

Use native `sysctl` controls to change a running system.

| Command | Result |
| --- | --- |
| `sysctl -d -a` | List kernel controls with units, limits, boot defaults and current generation. |
| `sysctl -n NAME` | Print the value alone. |
| `sysctl NAME=VALUE` | Set an unsigned decimal value and print the readback. |

Reboot restores defaults unless the optional network tuning file is applied.
A restarted provider uses its service defaults until an authorized caller reapplies policy.

## VM measurements

`make -j32 benchmark-vm` runs an optimized disposable 8 GiB guest. The dense
pass writes each 4 KiB page of 128 MiB. The sparse pass touches one byte
per 2 MiB. Both measure first-touch latency, a permuted read walk, fork
with one private write per span, and teardown. The guest checks the sum and
parent isolation. Look in `ports-vm/vm-results` under the build directory
for samples and the verified host CPU placement. See the [policy comparison](vm-compression-validation.md#transparent-page-policy) for the foreground latency test.

| Read-only counter | Interpretation |
| --- | --- |
| `vm.free_2m_spans` | Currently available aligned 2 MiB runs, excluding CPU caches |
| `vm.user_faults` | User fault resolution attempts, including retries and refused accesses |
| `vm.zero_pages`, `vm.cow_copies` | Published private zero-fill pages and copied COW pages, including checked-copy preparation |
| `vm.frame_requests`, `vm.frame_refills` | Single-frame cache requests and batch refills. Direct allocator calls bypass this cache. |
| `vm.tlb_shootdowns`, `vm.tlb_targets` | Invalidation transactions and remote receivers. A local retirement can have zero receivers. |

Counters cover the whole guest. CPU-local updates become visible at different
instants during sampling. Compare deltas on an otherwise idle system, along
with the cache and compression statistics below.

### Transparent huge pages

| Control | Meaning |
| --- | --- |
| `vm.thp.enabled` | 0 disables automatic allocation, 1 requires advice, 2 considers all eligible spans. Existing leaves retain their current size. |
| `vm.thp.pmd_fault` | Permit a 2 MiB leaf directly at first touch. Small folios and background promotion are separate controls. |
| `vm.thp.small_order` | PTE-mapped fault batches of 2^order pages. Zero disables small folios. |
| `vm.thp.file` | 0 disables large file faults, 1 (default) requires `MADV_HUGEPAGE`, 2 also considers sequential reads in automatic mode. |
| `vm.cache_folio_order` | Maximum order for ordinary aligned cache batches, up to one I/O batch. Zero uses the base-page allocator. |
| `vm.cache_folios`, `vm.cache_folio_pages` | Cache extent allocations and their 4 KiB page counts |
| `vm.thp.file_pmd`, `vm.thp.file_fallbacks` | Successful large file translations and attempted promotions left at base granularity |
| `vm.thp.background` | Allow dense-span promotion by the pressure coordinator while above the low watermark. |
| `vm.thp.defrag` | 0 disables migration, 1 queues deferred work (default), 2 attempts synchronous migration on advice, 3 combines 1 and 2. Mode 4 attempts synchronous migration on every large allocation miss. |
| `vm.thp.shrink_underused` | Reclaim cold zero-filled private pages without retaining compressed storage. |
| `vm.thp.compactions`, `vm.thp.compacted`, `vm.thp.migrated` | Scan attempts, extents evacuated and 4 KiB pages relocated |
| `vm.thp.reclaimed_zero`, `vm.lazy_discards` | Anonymous zero pages and disposable private pages released |
| `vm.thp.faults`, `vm.thp.small_faults` | Successful PMD and PTE-batch first touches |
| `vm.thp.fallbacks` | Speculative allocations declined by the reserve or allocator |
| `vm.thp.promotions`, `vm.thp.splits` | Hardware leaf size changes, including inheritance |
| `vm.thp.collapses`, `vm.thp.copied_pages` | Copied promotions and number of source pages copied |

## Clock, broker and service limits

| Control | Default; range | Application boundary |
| --- | --- | --- |
| `kern.fast_clock` | 1; 0–1 | Next libc clock read; never overrides common-TSC qualification |
| `net.core.somaxconn` | 4096; 0–2147483647 pending connections | Clamp at scoped listener creation or pathname Unix/TCP `listen()`, with a minimum effective backlog of one |
| `net.broker_rpc_pending` | Read-only requests | Copied network RPCs awaiting a reply or kernel retirement across providers |
| `vm.service_mapping_system_limit` | 0 (1/16 of managed RAM); pages | Admission of protected service aliases and fork-inert copies system-wide |
| `vm.service_mapping_space_limit` | 0 (1/64 of managed RAM); pages | New service aliases per address space. Lower values leave existing aliases and their charges intact |
| `vm.service_mapping_pages_used` | Read-only pages | Total prepaid and retained inert backing obligation across address spaces |
| `kernel.pty.max` | 4096; 0–2147483647 pairs | New PTY pairs in the boot devpts backing. Existing pairs retain their credits |
| `kernel.pty.nr` | Read-only pairs | Retained PTY pairs, including unlinked and quarantined pairs |
| `user.max_mnt_namespaces` | RAM-derived; 0–2147483647 namespaces | New mount namespaces per creator effective UID. Existing namespaces retain their charges until final release |
| `fs.mount-max` | 100000; 1–2147483647 mounts | New mounts per namespace, including each recipient of a propagation event |

## File cache and writeback

| Control | Default; range | Application boundary |
| --- | --- | --- |
| `vm.file_cache_pages` | 0 (automatic); optional cap of at least 32 pages | Per-filesystem residency admission; shrinking evicts on the next fill, with writeback and mapping revocation |
| `vm.page_batch_pages` | 32; 1–64 pages | Replacement-index reservation chunks and contiguous retirement/reclaim ranges; sampled per operation. Setting 1 retains grouped publication, ownership and read-fill admission |
| `vm.cache_max_pages` | 0 (automatic); optional cap of at least 128 pages | Soft global admission ceiling, sampled by the cache worker; retained pins/dirty reservations can delay shrink |
| `vm.cache_free_pages` | 4096; 128–65536 pages | Free-RAM reserve triggering bounded writeback/reclaim; no allocator recursion |
| `vm.inode_cache_entries` | 0 (VM pressure) | Optional per-mount inode threshold on miss/create |
| `vm.dentry_cache_entries` | 0 (VM pressure) | Optional per-mount name threshold on miss/create |
| `vm.parallel_reads` | 1; 0–1 | Next ext2 or ext4 read admission; resident file-data copies bypass the mount gate, cold fills can overlap |
| `vm.storage_profile` | 0; 0–8 banks | Zero disables diagnostic storage scopes; nonzero selects a global collection bank. Stopped-guest fixtures read per-CPU CPU/wall, latency and queue counters; see [storage profiling](storage-benchmark.md#running-the-storage-benchmark). |
| `vm.domain_profile` | 0; 0–1 | Enables timing of contended exclusive Domain::lock acquisition |
| `vm.domain_wait_ns`, `vm.domain_read_peak` | Read-only | Cumulative timed waits; maximum simultaneous shared owners of one domain |
| `vm.cache_refaults`, `vm.cache_evictions`, `vm.cache_shard_hits` | Read-only | Lossy refault observations, replacement retirements and resident shard hits |
| `vm.cache_descriptors`, `vm.metadata_reclaimed` | Read-only | Currently provisioned descriptor slots and reclaimed inode/dentry objects |
| `vm.cache_frames`, `vm.cache_dirty` | Read-only pages | Allocated payload frames and dirty cache pages |
| `vm.cache_reads`, `vm.cache_writes` | Read-only requests | Cache read and write request counters; a request can transfer several pages |
| `vm.readahead_pages` | 64; 0–64 pages | New logical-file and physical-object speculative windows; zero disables new automatic windows |
| `vm.fault_around_pages` | 16, range 1–512 pages | Read faults may install nearby resident file pages within this window. One selects only the faulting page. |
| `vm.page_mkwrite_pages` | 16, range 1–64 pages | Maximum window for [shared file write faults](vm-cache.md), including the faulting page. Set to 1 to disable speculative write admission. |
| `vm.read_ahead_windows` | 4; 0–4 windows | Persistent canonical read windows; zero selects the existing worker path for comparison |
| `vm.read_zero_full` | 0; 0–1 | Diagnostic comparison: clear entire read destinations instead of only sparse holes; successful I/O supplies allocated bytes in either mode |
| `vm.write_ahead_windows` | 2; 0–2 windows | Versioned canonical write snapshots, up to 128 pages each; zero leaves writeback to existing background/pressure/sync paths |
| `vm.io_completion_pages` | 32; 1–64 pages | Ordered write-version completion and read/write pin retirement chunks; one selects scalar completion, retaining affected-shard locking |
| `vm.read_inflight` | 0 (automatic), 0–1024 requests | Read window depth after merging adjacent spans. Zero follows the advertised queue depth. Demand fallback uses one request |
| `vm.write_inflight` | 0 (automatic), 0–1024 requests | Write window depth after merging. Zero follows the advertised queue depth. Drain accepted work before releasing a layout or snapshot |
| `vm.writeback_pages` | 128; 1–128 pages | New synchronous background/producer batches; retained asynchronous windows have separate bounds; explicit sync drains all |
| `vm.dirty_background_percent` | 25; 1–74 percent | Early writeback threshold; clamped below the effective device hard limit |
| `vm.dirty_device_pages` | 0 (automatic), optional cap of at least 128 pages | Limits dirty pages and reservations across all files on a device. Zero uses the RAM and percentage budget |
| `vm.dirty_pause_us` | 100; 0–10000 us | Maximum proportional ext2 or ext4 producer delay above background threshold; zero disables early producer help/delay, not hard admission |
| `vm.dirty_percent` | 50; 25–75 percent | Per-device admission aggregates physical pages, managed inode pages and separately owned publication credits; the global progress reserve remains enforced |
| `vm.dirty_age_ms` | 100; 0–60000 ms | Minimum age for new background selections; zero allows immediate eligibility. Explicit sync, pressure and per-device dirty limits bypass the delay |

## Scheduler

| Control | Default; range | Application boundary |
| --- | --- | --- |
| `kern.sched.protect_ns` | Build default 50000; 0–1000000000 ns | Next EEVDF dispatch; does not switch scheduler family or alter a running request |
| `kern.sched.request_ns` | 5000000; 250000–20000000 ns | CPU-local EEVDF initial and future request length. A change takes effect at renewal. This and the following scheduler experiments are read-only under FIFO and shared-LLC EEVDF. |
| `kern.sched.short_bursts` | 1 with workload groups, 0 with the flat control; boolean | Auto threads cap the next request at 1 ms after a sub-millisecond CPU burst followed by at least as much sleep, while the current burst is still under 1 ms. |
| `kern.sched.wake_defer_ns` | 0; 0–50000 ns | Experiment: let a busy CPU use its imminent fair deadline for ordinary remote wakes. Requires a qualified common TSC. |
| `kern.sched.input_wakeup` | 0, boolean | CPU-local EEVDF may prefer the signed input owner's eligible waiter on a physical report. Source and CPU budgets bound preferred dispatch. |
| `kern.sched.idle_wake` | 0, range 0–2 | 0 keeps ordinary placement except for [userspace filesystem](userfs.md) and direct stream handoffs, which use mode 1. Mode 1 allows off-stack untimed wakes to move from a busy home CPU to an idle physical core in the same LLC. Mode 2 also considers an idle home CPU with a busy SMT sibling, with a 5 ms per-thread cooldown for those moves. |
| `kern.sched.handoff_ns` | 5000, range 0–20000 ns | CPU-local EEVDF budget for [short IPC exchanges](scheduler-interactive.md#ipc-handoffs). Zero disables kernel monitor attempts and cross-LLC stream probes. |
| `kern.sched.smt` | 1; 0–2 | CPU-local EEVDF with LLC assistance. 0 uses ordinary peer ordering, 1 breaks idle push ties in favor of an empty physical core, and 2 also enables experimental idle-core reschedule requests. |
| `kern.sched.smt_process` | 1; boolean | With topology-aware CPU-local EEVDF, LLC assistance and nonzero `kern.sched.smt`, prefer a running same-process sibling on an otherwise tied destination. Applies on future placement decisions. |

## Executable mappings and reclaim

| Control | Default; range | Application boundary |
| --- | --- | --- |
| `vm.image_maps`, `vm.image_shared_faults`, `vm.image_private_faults`, `vm.image_cow_faults` | Read-only, initially 0 | Successful library reservations and cache-backed/private image fills/COW copies; [interpretation and limits](runtime-loader.md#demand-paged-images). These count events, not unique physical RAM |
| `vm.image_reclaim` | 1; 0–1 | Enables opportunistic removal of clean image PTEs; sampled per revocation. In-flight work may finish after a change |
| `vm.image_reclaim_age` | 1; 0–1 | Accessed-bit second chances for aged image reclaim. Forced sweeps and final strong-pressure attempts bypass aging |
| `vm.image_reclaim_ptes`, `vm.image_refaults` | Read-only PTEs | Removed image translations and subsequent faults through nonresident image markers, including inherited markers; not unique physical pages |
| `vm.image_second_chances`, `vm.image_reclaim_scans` | Read-only PTEs | Hot image aliases observed/aged and cached image aliases inspected during reclaim probes |
| `vm.image_fault_retries` | Read-only faults | Prepared image fills rejected by a changed/closed cache publication epoch |
| `vm.reclaim_pages` | 0 pages | WRITE requests one synchronous bounded cache sweep without aging; zero does nothing. READ returns the last admitted budget, not reclaimed RAM. Skipped/pinned/failed pages can prevent progress; backend work runs outside the settings lock |

## Compressed pages

| Control | Default; range | Application boundary |
| --- | --- | --- |
| `vm.compress.enabled` | 1; 0–1 | New automatic/direct compression admission; stored pages survive disabling and remain readable. Explicit root sweeps remain available |
| `vm.compress.pool_bytes` | 25% managed RAM; 0–64 TiB | Future pool physical allocation cap, including metadata; grows on demand. Shrink/zero preserves existing entries |
| `vm.compress.workers` | 1 below 8 CPUs, 4 otherwise; 1–4 | Adaptive concurrency ceiling; scheduler-managed workers, no CPU pinning |
| `vm.compress.scan_pages`, `vm.compress.budget_us` | 256 descriptors, 2000 us; 16–4096, 100–10000 | Per-turn scan/time checkpoints; a single alias transaction can exceed the time checkpoint |
| `vm.compress.age_ms`, `vm.compress.reject_ms` | 250 ms, 5000 ms; 1–60000 each | Two age windows before cold admission; recent refaults extend protection. Poor-savings retry delay |
| `vm.compress.min_saving` | 512 bytes; 128–3072 | Required per-page saving after size-class rounding, excluding pool startup/fragmentation |
| `vm.compress.reclaim_pages` | 0; 0–32768 descriptors | One synchronous owned-page scan outside the settings gate; skips/busy pages count against work, and readback is the last budget |
| `vm.compress.pageouts`, `vm.compress.restores`, `vm.compress.pool_used` | Read-only | Completed transitions and charged pool bytes, not unique process residency |
| `vm.compress.logical_bytes`, `vm.compress.encoded_bytes`, `vm.compress.metadata_bytes`, `vm.compress.net_bytes` | Read-only bytes | Logical stored contents, encoded payload, in-pool metadata and nonnegative logical-minus-charged savings; descriptor/global VM overhead excluded |
| `vm.compress.capacity_rejects`, `vm.compress.savings_rejects`, `vm.compress.alloc_failures`, `vm.compress.scans` | Read-only | Pool admission/codec/allocation rejections and examined descriptor budget |
| `vm.compress.direct_attempts`, `vm.compress.direct_progress`, `vm.compress.waits`, `vm.compress.restore_failures`, `vm.compress.reserve_pages` | Read-only | Direct sweeps/proven free-frame progress, phase wait attempts, failed decodes/allocations and remaining emergency frames |
| `vm.compress.pageout_ns`, `vm.compress.restore_ns`, `vm.compress.restore_max_ns`, `vm.compress.worker_ns`, `vm.compress.worker_cpu_ns` | Read-only ns | Cumulative successful pageout time, restore time/max, controller compression wall time and sampled CPU time. Wall intervals include preemption |

## Filesystem allocation and scratch buffers

| Control | Default; range | Application boundary |
| --- | --- | --- |
| `vm.ext2_peak_publishers` | Read-only, initially 0 | Boot-long maximum of simultaneous ext2 publication leases |
| `fs.ext2.reclaim_blocks` | 4096; 1–4096 blocks | Sampled once at VFS truncate/final orphan reclamation; target retired blocks per edit, with scratch limits and up to three empty ancestors retired during unwind |
| `fs.ext2.reservation_blocks` | 64, 0–32768 filesystem blocks | Sampled per bounded write/mapped admission; zero bypasses data-window hints, positive values renew advisory placement windows. Allocation remains immediate; default ext2 disk persistence is buffered, with explicit synchronization |
| `fs.ext4.reservation_kib` | 8192 KiB, 0–131072 | Growing-file locality goal, capped by one block-group bitmap. Zero disables the hint. This does not preallocate blocks. |
| `fs.ext4.max_batch_time` | 15000 µs, 0–1000000 | Caps how long a synchronous caller may wait for active writers to join its commit. The moving average of previous commits sets the actual budget. Zero disables waiting for new joiners. |
| `fs.ext4.full_commits`, `fast_commits`, `checkpoints`, `log_bytes`, `aborts` | Read-only | Boot-wide [journal counters](ext4.md#what-a-commit-does). Each name has the `fs.ext4.` prefix. |
| `vm.range_mapping` | 1; 0–1 | Use optional range/hole backends and inode-local mapping reuse; zero selects the one-page callback. Mutation-private metadata reuse is independent |
| `vm.scratch_pages` | 1/64 of managed pages, adjustable from zero to managed RAM | Retained operation-buffer backing, including active pooled borrows; zero selects uncached allocation. Idle backing is reclaimable, active buffers are never revoked |
| `vm.scratch_hits`, `vm.scratch_misses` | Read-only | Boot-long reused/new-backing borrow counts; misses include allocation failures |
| `vm.scratch_backing` | Read-only pages | Charged pooled backing, including allocations in progress; excludes uncached overflow borrowers |

Scratch records grow with demand in CPU-local shards. Size-indexed idle
records can be borrowed on another CPU. Only active generations can release
a buffer. Lowering the page budget or reclaiming idle buffers cannot revoke
live I/O.

## Socket buffers and IP limits

| Control | Default; range | Application boundary |
| --- | --- | --- |
| `net.core.rmem_default`, `net.core.wmem_default` | 212,992 bytes each | Kernel defaults for new UDP sockets. The send default also applies to new Unix sockets and copied transports. |
| `net.core.rmem_max`, `net.core.wmem_max` | 212,992 bytes each | Clamp the UDP socket option hint before doubling it. The send maximum also applies to Unix sockets. |
| `net.tcp.recv_window` | 65535; 32768 through current ceiling | Future handshake target; fixed when autosizing is off |
| `net.tcp.recv_window_max` | 32 MiB; up to 65535 × 16384 bytes | Future handshake growth ceiling; existing scales/ceilings stay frozen |
| `net.tcp.recv_autotune` | 1; 0–1 | FreeBSD-derived automatic receive growth for future sockets without explicit sizing |
| `net.icmp.quote_history_bytes` | 212,992 bytes per address family per discovered NIC queue group | Shared budget for both families' ICMP transmit history. Reductions limit growth and retain previously charged slots until the owner drains or closes. |
| `net.ipv6.slaac_max_addresses` | 16 addresses per link | Common admission policy for all links. Existing addresses count toward new SLAAC additions. Zero disables the check. |
| `net.ipv6.tx_queue_bytes` | 1,514,000 bytes per link queue owner | Total queued datagram payload and record bytes. A reduction leaves existing records to drain. Zero disables queued output while preserving immediate sends. |
| `net.ipv6.neigh.unres_qlen_bytes` | 212,992 bytes per next hop | Within the aggregate transmit budget, unresolved peers may evict their own oldest queued datagrams to admit a new one. Zero disables unresolved admission. |
| `net.ipv4.tx_queue_len` | 1,000 frames per owner | Admission limit for the demand-allocated IPv4 Ethernet queue. A lower target allows queued frames to drain before it admits more. |
| `net.ipv4.neigh.gc_thresh2`, `net.ipv4.neigh.gc_thresh3` | 512 / 1024 entries per owner | Soft collection and hard admission thresholds. Collection preserves neighbors with pending packets. |
| `net.ipv4.neigh.unres_qlen_bytes` | 212992 bytes per next hop | Charges pending packet bytes and record overhead. A reduction applies to new admission. |
| `net.ipv4.ipfrag_high_thresh`, `net.ipv6.ip6frag_high_thresh` | 4194304 bytes each | Independent family-wide reassembly budgets across links and owners. Existing fragment queues retain their charges through a reduction. |
| `net.tcp.rx_pool_bytes` | RAM-derived; minimum funds owner reserves | Shared receive allocation budget. Reduction retains existing and in-flight credit. |
| `net.tcp.rx_pool_*`, `net.tcp.recv_growth*`, `net.tcp.recv_queued`, `net.tcp.zero_windows`, `net.tcp.rx_refill_*`, `net.tcp.rx_budget_denied` | Read-only | [Receive allocation, occupancy, flow-control and refill diagnostics](network-tcp.md#runtime-controls-and-observation); inspect outside timed intervals |
| `net.tcp.delack_us` | 20000; 0–200000 us | Network owner checkpoint; zero selects immediate ACKs |
| `net.tcp.window_updates` | 1; 0–1 | Network owner checkpoint; coalesce standalone window updates |

## NIC credits and network work budgets

| Control | Default; range | Application boundary |
| --- | --- | --- |
| `net.nic.rx_credits` | 0; 0–32768 buffers | Zero adapts to burst pressure per queue. Positive values request a fixed posting target, clamped to the negotiated queue depth |
| `net.nic.tx_credits` | 0; 0–32768 buffers | Automatic starts at four or the negotiated depth, whichever is smaller, and grows when pending output exhausts funded credits. Positive values select a fixed posting target, clamped to the negotiated TX depth; accepted TX remains owned until completion |
| `net.worker_batch` | 16; 1–64 commands | Copied socket commands per owner turn; published at owner checkpoint |
| `net.work.cross_items` | 96; 1–4096 items | Total cross-owner callbacks per turn, shared across all sources/classes |
| `net.tcp.consume_batch` | 0; boolean | Drain adjacent TCP segments from the same published batch. Each segment consumes a turn credit. The next timer checkpoint also bounds the batch. |
| `net.tcp.queue_placement` | 0; 0–1 | Prefer the common external RX owner for new TCP sockets when its stream and command load permits. Zero selects cookie placement. |
| `net.work.cross_us` | 1000; 1–100000 us | Cross-owner time target, checked at timer checkpoints; no callback preemption |
| `net.work.timer_items` | 32; 1–256 callbacks | Maximum successful cross-owner callbacks between additional timer/time checks |
| `net.work.direct_batch` | 16; 1–512 requests | Direct request allowance per owner turn; expiry still visits all bindings |
| `net.work.hint_batch` | 32; 1–256 messages | Advisory copied NIC hint allowance per attached link/turn |

Residency is a policy ceiling, not a memory reservation. Pinned pages, dirty-state
retirement and the global cache budget can prevent immediate admission. Lowering a
limit does not discard data or revoke existing authority. Already queued readahead
may finish after disabling it. Network batching bounds selected command/owner
queues, not every device or protocol loop.

## Authority and API

`<tunix/sysctl.h>` defines versioned READ, WRITE and NEXT requests. Kernel reads
require an unconfined process; writes additionally require effective UID zero in an ordinary process or signed init.
Unknown names return ENOENT, invalid values ERANGE, stale nonzero generations
EAGAIN. A zero write generation selects an unconditional update. Initialize a fresh
request for each operation: returned flags and metadata are output, not inputs.
NEXT starts with cursor zero and returns ENOENT after the final entry.

Kernel generations cover configuration updates across the catalog; read-only
observations may advance independently. Service generations belong to the
selected provider's configuration. A successful update followed by failed user
copyout can have taken effect; read back before deciding whether to retry. This is
not a transactional multi-setting API. Runtime controls cannot enable unsupported
CPU instructions or bypass a subsystem's fixed safety limits.

Service tuning uses TU_NET_TUNING on existing network-management descriptors.
INSPECT permits reads; CONFIGURE and descriptor write rights permit updates.
Provider incarnation and attenuation remain enforced, including in confinement
when a descriptor has been explicitly delegated. The command uses the caller's
process-bound network context. `net.*` is not a kernel-global registry, and kernel
`-a` does not enumerate service instances. Use `sysctl -d net.worker_batch` for
the current provider. Address configuration and tuning share a generation, so
concurrent administrators must refresh after EAGAIN.

The native interface does not implement Linux numeric sysctl or BSD sysctlbyname.
Single-key legacy read queries can still use BusyBox's file-based applet in an
opted-in compatibility namespace. Native writes never fall back to compatibility
files. See [compatibility views](observation-compatibility.md).

## Network work budgets and persistent policy

The common owner loop rotates source/work classes under one shared cross-owner
allowance; adding sources does not multiply that allowance. Commands, direct
requests and NIC progress retain separate opportunities, and protocol timers
progress every turn even with a saturated cross-owner queue. The controls above
are independent validated parameters, sampled at turn/batch boundaries after
configuration publication. They affect callback execution, not immutable queue
capacity or worker topology. A large timer interval can overshoot the requested
time target; expensive individual callbacks are not preempted by these settings.

```sh
sysctl -d net.work.cross_items
sysctl net.work.cross_items=128 net.work.timer_items=16
sysctl -p /etc/network/network-srv.conf
```

`sysctl -p [FILE]` loads network settings only; its default is
`/etc/network/network-srv.conf`. Init applies that optional file before `ifup -a`.
The loader reads one line at a time and grows the assignment list as needed.
Setting names fit the native sysctl request. File and line sizes have no separate
tuning-loader ceiling. The entire file and its provider metadata are checked
before the first write, and writes follow file order.
Example contents:

```text
# Decimal values; comments and whitespace are allowed.
net.worker_batch = 16
net.work.cross_items = 96
net.work.cross_us = 1000
net.work.timer_items = 32
net.work.direct_batch = 16
net.work.hint_batch = 32
```

The file is limited to 8 KiB/32 unique `net.*` assignments. It supports no shell
hooks, environment expansion or includes. The tool validates the whole syntax
and all names/writability/current ranges before the first write. One retained
CONFIGURE capability addresses one exact provider incarnation. It then applies
settings in file order with generation checks.

This is not an atomic multi-key
transaction: a concurrent change, dependent range change, provider failure or
failed reply may leave settings applied. Errors report how many writes were
acknowledged and require inspection; the tool does not automatically retry or
roll back. Related controls may need separate ordered invocations when their
current validation ranges depend on each other.

The optional file is not created automatically. It survives only on a persistent
root; fresh `make demo` roots are recreated. Reapplying it after provider restart
requires a new authorized capability. Packet workers perform no configuration
file I/O. Boot reports tuning failure and continues with defaults or the applied
prefix, preserving a usable shell for inspection.

## Benchmarking

`make benchmark-storage STORAGE_BENCH_SYSCTL="vm.readahead_pages=0 vm.dirty_percent=50"`
sets controls through the installed command before the benchmark, checks readback,
and records the catalog beside serial timings. Reuse the same built image for
comparisons; run VMs sequentially with the documented affinity and no concurrent
builds. Keep command JSON, actual settings and source/image hashes with results.
See [storage benchmarks](storage-benchmark.md). A larger budget is not necessarily
faster: compare latency, throughput and contention, not only total completion time.

Persistent cache I/O shares a cap of half the filesystem residency budget across
pending reads and writes. Reducing a window knob stops new admission; accepted
requests still retire. Small caches automatically use demand/background paths.
These controls change overlap, not `fsync` or device-flush semantics.

## Realtek NIC diagnostics

The opt-in physical driver exposes `nic-info --stats` and scoped root-only
`nic-info --moderation [RAW16]`. The latter uses the RTL8168H register encoding,
not generic microseconds, and zero disables moderation. It is a userspace driver
control rather than a kernel sysctl. See [Realtek](rtl8169.md) for authority and
measurement limits; existing network-service budget controls remain applicable.

## Network owner profiling

`sysctl net.profile=1` enables owner-local measurement in the selected
`network-srv` incarnation; `net.profile=0` disables it. Configuration rights are
required. It defaults off, does not pin workers and changes no queue/timer policy.
Read-only `net.profile_*` counters are cumulative until provider restart; compare
before/after samples around a transfer. Counters cover turns, clock calls, NIC
RX/TX frames, kick attempts, received hints and waits. Stage counters ending in
`_ticks` measure control/cross-owner work, NIC transport, direct socket dispatch,
maintenance and waiting. Direct completion wake and ordered readiness publication have
separate call and nested elapsed-tick counters. `net.profile_clock_ticks` is nested within those stages,
not an additional phase.

Timestamps use ordered TSC reads. They measure elapsed time including interrupts
and descheduling, not execution cycles; samples whose endpoint CPU IDs differ
are discarded and counted in `net.profile_migrations`. A leave-and-return
migration cannot be detected. Published fields are independent atomic samples
from completed owner turns, not one coherent snapshot. An asleep owner's wait
time appears only after it wakes. Instrumentation perturbs throughput, so retain
separate profiling-disabled samples. Normal turns perform no profiling TSC reads
or counter publication. Query explicit names: kernel `sysctl -a` does not
enumerate this provider.

During a transfer, the deltas of `net.profile_tcp_nic_same_owner` and
`net.profile_tcp_nic_cross_owner` count TCP segments for non-listener bindings
seen in a NIC receive batch. They distinguish logical NIC/TCP owner placement
before queueing or drops, across both IP families. They count control segments
as well as data. A scheduler migration does not change logical ownership.

NIC profiling also counts `net.profile_rx_batches` (nonempty CQ snapshots),
`net.profile_rx_credit_batches` (snapshots returning at least the current RX
posting ceiling), and `net.profile_tx_pressure` (turns with output left after
posting TX). These indicate software batching pressure, not hardware ring loss.

### Adaptive RX credits

Automatic RX starts with eight posted buffers, clamped to queue depth. The
owner counts received frames across drain turns in a three-millisecond window.
This estimates the buffers needed to cover a short scheduling or refill gap
even when individual CQ batches are small. Half a target's worth of arrivals
doubles a funded target; a quarter refreshes its one-second retention timer.
Below that level the target halves once per quiet second down to its floor.
Cancellations contribute no traffic.

Each lane uses its existing pump timestamp.
Payload banks are charged on demand. Resource pressure leaves funded credits
usable and schedules a retry. Shrinking cancels surplus posts and releases whole
idle tail banks after the peer has observed completion consumption.

With profiling enabled, `net.profile_rx_bank_grows`,
`net.profile_rx_bank_trims` and `net.profile_rx_bank_refusals` count successful
growth, released banks and resource refusals beyond startup. The sysctl
reads back the requested policy; each queue applies it within its geometry.

Queue depth is negotiated at enrollment. The driver recommends one page of
records (64 entries) per direction, or 256 RX entries on the N100 Realtek.
`NIC_QUEUE_ENTRIES=N` selects an explicit power of two from 2 through 32,768
at build time; zero uses each driver's recommendation.

### TCP ingress and ACK counters

TCP ingress profiling counts accepted-owner data segments (`net.profile_tcp_data`),
segments starting beyond the cumulative ACK (`net.profile_tcp_gaps`) and failed
owner handoffs (`net.profile_tcp_handoff_drops`). Gaps include reordering. The handoff total counts discarded
segments; one rejected batch can account for several. The earlier
`net.profile_tcp_drop_lane` counter remains readable. Oversized payloads are
counted in `net.profile_tcp_drop_size`. Compare interval deltas after traffic
stops because live keys are sampled independently.

TCP ingress first tries the private SPSC lane. Each worker keeps a separate
overflow FIFO per destination. At half occupancy the producer requests spare
backing based on the observed batch count. It borrows prefaulted chunks from
`net.tcp.rx_pool_bytes` for the batch metadata and bytes. Profiles count batches
retained and later published in `net.profile_tcp_deferred` and
`net.profile_tcp_retried`. A lack of prepaid backing can still discard segments
and increments `net.profile_tcp_drop_pool`. A full lane alone no longer counts
as a dropped segment. Retry work is bounded per destination per turn.

`net.profile_tcp_acks`, `net.profile_tcp_sack_acks` and
`net.profile_tcp_credit_bytes` accumulate emitted ACKs, ACKs carrying SACK and
scaled advertised credit. Divide credit by ACK count over the same interval for
a packet-weighted mean advertised window.

For cross-owner TCP, compare `net.profile_tcp_peer_segments` with
`net.profile_tcp_peer_batches` to measure ingress aggregation. The output
direction counts published TCP records and their queue-credit hints in
`net.profile_tcp_peer_outputs` and `net.profile_tcp_peer_credit_hints`.
`net.profile_packet_retire_hints` counts packet-pool reclamation callbacks
across protocols. `net.profile_ingress_peer_notices` and
`net.profile_other_peer_notices` count peer event publications through the
worker hint path during NIC ingress and other phases respectively. Multiple
hints can share a publication, and a publication can find the consumer awake.

Placement requires all discovered external interfaces to have a single queue.
Then worker zero owns any external route, even before the application supplies
a destination. At TCP socket creation, an idle common owner takes the new socket.

Otherwise cookie selection wins, except when it would add to the NIC worker
and that worker is already ahead of a peer by two or more units of load.
The estimate sums pending copied commands and allocated
IPv4/IPv6 stream endpoints, excluding listeners and orphans. The estimate is
advisory. Accepted flows keep their tuple-based assignment; existing endpoint
IDs, direct mappings and CPU affinity survive a tuning change.

### Kernel wait counters

`net.profile_kernel_wait_calls` counts worker event-wait syscall entries;
`kernel_parked_waits` counts successful waits that actually switched away;
`kernel_wake_calls` counts armed worker-event futex wake syscalls from profiled
workers. Peer publish and consume ticks cover successful ingress publication
and TCP processing respectively. TSC spans can include descheduling. The
`peer_publish`, `peer_consume`, `worker_wait` and `worker_notify` profile
families also sample the thread CPU clock every 256 calls. Each exposes
`_samples`, `_cpu_ns` and `_clock_ns` under `net.profile_`. Subtract the
empty clock-pair total before dividing by the sample count. Wait CPU excludes
time asleep but includes user polling. Notify samples include unarmed events.
Nested notify samples can overlap publish or consume time.

The wait-loop counters distinguish predicates already different on the first
scan (`wait_changed_scan`), brief-wait attempts (`wait_briefs`) and fast
rescans which observed a change after such an attempt
(`wait_changed_after_brief`). Any observed predicate can change during this
interval, including one other than the monitored word. Every 256th profiled
wait also records thread-CPU intervals for scanning, the brief wait, rescan
and arming, the combined wait syscall, and disarming. These are raw successive
clock intervals with clock-read overhead. The adjacent empty pair in
`wait_phase_clock_ns / wait_phase_samples` estimates the per-interval overhead. Divide syscall/disarm totals by
`wait_syscall_samples`; use `wait_phase_samples` for the other intervals.
The syscall includes enrollment, readiness checks and teardown; time asleep
is excluded. Sampled kernel waits additionally expose `wait_setup_ns`,
`wait_retirement_ns`, `wait_kernel_clock_ns` and `wait_kernel_samples`.
Subtract one empty clock pair per measured interval. Sysctl names share the `net.profile_` prefix.

With owner profiling enabled, `net.profile_tcp_direct_reads` and
`net.profile_tcp_broker_reads` count application TCP read offers by transport.
The matching `_read_bytes` values count offered payload, including peeks and
later cancellations. Sample differences across a single transfer.

With `net.profile=1`, `net.profile_tcp_window_bytes` counts TCP stream bytes
collected from committed application cursors. `net.profile_tcp_window_batches`
counts immutable receive publications. Compare their interval deltas with
`net.profile_tcp_direct_reads` and `net.profile_tcp_broker_reads` to distinguish
local consumption from transactional reads. Peeks do not consume bytes.
