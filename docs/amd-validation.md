# AMD return qualification (2026-10-26)

Development uses both the Ryzen 9 9950X and Intel N100; this report records the
9950X run, and [Intel validation](intel-validation.md) records the N100 run.
The qualification host was a Ryzen 9 9950X (Zen 5), Linux
`7.2.12-jbox3-xanmod1`, with KVM API 12. It has 16 cores, 32 threads,
two LLCs, native MONITORX/MWAITX, INVPCID, AVX-512 and CET. It does not expose
PCID. All commands ran directly on this host; no container was involved.
Raw logs, commands, host probes and result manifests are in
`build/amd-validation/`. Generated evidence is deliberately excluded from Git.

## CPU and wait coverage

The maintained QEMU fork exposes MWAITX only with native host support, KVM's
MWAIT exit-disable capability and `cpu-pm=on`. It requires `migratable=off`, honors
explicit masking, and blocks live migration even with invariant TSC masked.
TCG cannot provide this native path. The policy test exercises positive exposure,
masking, disabled cpu-pm, migratable profiles and actual migration refusal.

`make run` now defaults to `QEMU_WAIT=auto`: the MWAITX launch profile on this
supporting host/fork, otherwise WAITPKG. This chooses launch options, not a claim
that the instruction executed. Kernel and libc qualification remain authoritative.
The explicit profiles and `QEMU_WAIT=none` remain available.

Passed functional checks include:

- `make test`, the production GPR instruction audit and BIOS/UEFI boots,
  including four-vCPU 5-GiB boots through the native Bash command suite.
- Four-vCPU KVM/common-TSC/TLB/shootdown tests with PCID inactive and INVPCID
  available, plus ordinary MONITOR and forced MONITORX (`monitor=off`) runs.
- Userspace regressions at one and sixteen vCPUs, including process/COW and
  address-space changes; extended-state backend and CET suites.
- Required MWAITX service execution, AUTO, and explicitly masked fallback.
  Required runs recorded worker hardware-helper attempts with zero PAUSE fallback.
- `make test-mwaitx`: real CPL3 timed waits, monitored stores and native exit-rate
  qualification. CPUID exposure alone is never counted as execution evidence.
- Production service-demo, keyboard and framebuffer checks under BIOS/UEFI.

Reproduce the principal CPU checks sequentially:

```sh
make qemu-build
make test-qemu-mwaitx
make -j2 test-mwaitx
make -j2 test-kvm KVM_TEST_CPUS=4
make -j2 test-kvm-monitor KVM_TEST_CPUS=4 KVM_TEST_CPU=host,migratable=off,monitor=off
make -j2 test-service-execution SERVICE_TEST_WAIT=mwaitx USER_TEST_CPU_PM=1
make -j2 test-service-execution SERVICE_TEST_WAIT=auto USER_TEST_CPU_PM=1
make -j2 test-service-execution SERVICE_TEST_WAIT=auto USER_TEST_CPU_PM=0 \
  USER_TEST_CPU=host,migratable=off,mwaitx=off,waitpkg=off
```

Active PCID and WAITPKG were not available on this AMD host; subsequent
[Intel return validation](intel-validation.md) covers them with the newer code.
No AMD feature bit was fabricated to exercise either. Physical power/residency
benefits are not established by legal instruction execution or helper-attempt counters.

## AMD-Vi changes and device evidence

The former DMA reproducer exposed QEMU faults: truncated requester IDs and event
addresses, missing events on cached permission denial, lost overflow status when
interrupts were masked, and a writable leaf overriding read-only parent rights.
The maintained fork fixes these, checks interrupt-table bounds, and reports rejected
MSIs with requester/domain/address attribution while respecting IG/SupIOPF.
Qtests use real downstream EDU transactions and independent canary/event checks.
They also verify queue stalling/resumption and the architectural overflow status.

The kernel AMD backend now supports owned, ordered COMPLETION_WAIT tokens and
per-requester interrupt tables. Unassigned requesters remain interrupt-blocked;
DMA and IRQ permissions are independent. IVRS special-device entries resolve the
IOAPIC requester. Matching legacy/extended alternatives are accepted; conflicting
ownership or duplicate records are refused transactionally.

Route changes use the approved sleepable prepare/commit contract. A BSP-pinned
ordinary thread serializes route control, updates the AMD interrupt entry under
the engine submission mutex, releases that mutex and waits for invalidation.
Only the final masked IOAPIC register transaction excludes interrupts. The source
stays masked across migration, and a failed preparation cannot be unmasked.
Stable reserved vectors retain EOI metadata after migration and retirement.
Because the AMD table index differs from the delivered vector, activation requires
LAPIC EOI-broadcast suppression and IOAPIC directed EOI support. Hardware lacking
those capabilities is refused by this bounded backend. Intel retains its immutable
IOAPIC destination/vector bank through the same preparation interface.

AMD fault interrupts use the architected XT event-control register, requiring
XTSup. The intake worker rechecks event production after unmasking; an event
arriving during a masked drain cannot strand work. Lost attribution/overflow
closes the unit and retains DMA backing. Uncertain invalidation remains fail-stop.
An OVMF handoff fix verifies that the known emulated AMD unit is stopped before
clearing its firmware-left PCI bus-master bit; active unknown firmware engines
remain refused.

Passed on both BIOS and OVMF, using `IOMMU_TEST_VENDOR=amd`:

- DMA default denial, allowed transfers, permissions, foreign/unmapped/retired
  faults, ordered completion tokens and canaries.
- MSI isolation/compatibility rejection, IOAPIC migration and repeated level
  delivery, keyboard input and live ACPI SCI.
- Userspace DMA/IRQ services, rollback, two instances and restart.
- Three queue-pressure rounds: 238 real pending descriptors, retryable activation,
  reserved containment capacity, host-resumed completion and DMA/IRQ recovery.
- Posted-write retirement, missing-readback quarantine, retained role/resource
  charges, independent peer progress, unit overflow containment and deliberate
  invalidation-timeout fail-stop.
- Group refusal with ACS disabled, multifunction ownership/regrant, and confined
  e1000e raw TX/RX plus graceful/forced restart (40 host-observed frames per run).

For example, run these targets individually, not as parallel VM goals:

```sh
make -j2 test-iommu IOMMU_TEST_VENDOR=amd
make -j2 test-iommu-interrupts-uefi IOMMU_TEST_VENDOR=amd
make -j2 test-device-userspace IOMMU_TEST_VENDOR=amd
make -j2 test-device-queue-uefi IOMMU_TEST_VENDOR=amd
make -j2 test-device-unit-containment IOMMU_TEST_VENDOR=amd
make -j2 test-nic-uefi IOMMU_TEST_VENDOR=amd
```

Intel DMA/device/NIC regressions also run on this AMD host: emulated IOMMU vendor
is independent of host CPU vendor. The two-engine fixture now also supports AMD-Vi. BIOS/OVMF multi-unit execution,
three rounds of independent queue pressure/recovery, and secondary-only overflow
containment passed. The emulator qtest verifies distinct DMA translations at the
same IOVAs, independent completion streams and fault status. The kernel checks
each AMD unit's stopped control bank by firmware unit identity, independently of
the IOMMU that owns that unit's PCI requester. Evidence is retained under
`build/platform-next/` and the existing device-user/queue/retirement result paths.
Use `IOMMU_TEST_VENDOR=amd` with each `test-device-multi-*` target and its `-uefi`
variant. The bounded two-segment fixture additionally passes both emulated vendors
through BIOS/OVMF userspace DMA/IRQ, queue pressure and overflow containment;
`build/platform-next/segments-results.json` records the sequential matrix.
`test-device-segments`, `test-device-segment-queue` and
`test-device-segment-overflow` expose those profiles. Both segments use BDF
01:00.0 with actual independent ECAM and DMA routing. Physical firmware handoff,
real isolation groups and physical-device reset/DMA qualification remain separate gates. No host device was
assigned and no host network interface was used.

## Pinned performance protocol

Use exactly two vCPUs, sequential VMs and no concurrent build/stress. Current
verified placements are same-LLC `1,2`, split-LLC `1,9`, and SMT siblings `1,17`.
Helpers use `0,8,16,24`, excluding the vCPU cores and their siblings. These IDs are
host-specific; rediscover them after moving computers. Affinity prevents migration,
not unrelated host interrupts or execution. Require common-TSC/CPL3 qualification
and actual MWAITX attempts for every required-backend run.

```sh
make -j2 benchmark-userspace USER_TEST_CPU_PM=1 SYNC_BENCH_REQUIRE_BACKEND=mwaitx \
  SYNC_BENCH_VCPU_CPUS=1,2 SYNC_BENCH_HELPER_CPUS=0,8,16,24
make -j2 benchmark-service USER_TEST_CPU_PM=1 SERVICE_BENCH_REQUIRE_BACKEND=mwaitx \
  SERVICE_BENCH_VCPU_CPUS=1,2 SERVICE_BENCH_HELPER_CPUS=0,8,16,24
```

Retain raw serial, result samples, image/emulator hashes and verified affinity.
See [synchronization](synchronization.md) and [whole-service benchmark](service-benchmark.md)
for workload/counter limits. Guest scheduled time is not host residency or power.

### Results and policy decision

All eight pinned runs qualified MWAITX and verified affinity: three same-LLC
synchronization boots, one split-LLC boot, one SMT boot, and three same-LLC
whole-service boots. Each synchronization group has nine measured samples after
two warmups; each service group has five samples. The retained manifests are
`build/amd-validation/benchmark-results.json` and `benchmarks/*/results.json`.
The tested/published QEMU gitlink is `6b347c67b1fe30e109485b0aab96c47fda501016`.

The following ranges span the three same-LLC boots' per-group medians, using two
guest worker threads. They are not pooled percentiles or confidence intervals.

| Synchronization workload | PAUSE median ns/op | MWAITX median ns/op |
| --- | ---: | ---: |
| Condition ping-pong | 5,072–5,088 | 2,738–2,966 |
| Semaphore ping-pong | 5,036–5,101 | 813–849 |
| Longer critical section | 38.9–45.1 | 46.9–48.1 |
| Paired locks | 36.7–38.1 | 39.9–41.5 |

The single split-LLC boot reverses the latter two comparisons: critical-section
medians were 83.9 ns/op with PAUSE versus 52.1 with MWAITX; paired locks were
70.5 versus 46.9. Independent-lock controls also vary, so these short workloads
cannot justify a universal backend policy. The split/SMT profiles need repeated
boots before treating placement differences as stable effects.

Whole-service required-MWAITX samples recorded 51,387, 53,585 and 52,310 worker
hardware attempts per boot with no PAUSE fallback. Small isolated copied requests
favored PARK (28.6–29.4k requests/s) over MWAITX (26.7–27.5k); 64-KiB shared
requests at depth eight were close (17.4–18.2k versus 17.7–17.8k). Mixed-load
latency wins in the first two boots did not repeat consistently in the third.
These workload-dependent results leave the existing AUTO policy unchanged:
qualified MWAITX remains available for locks and events, while the previously
measured WAITPKG mutex/RW exception remains specific to that backend. No
scheduler policy, spin budget or cache/SMT algorithm was changed.
