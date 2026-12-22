# AMD host and MWAITX checks

The maintained QEMU fork exposes MWAITX only with native host support, KVM's
MWAIT exit-disable capability and `cpu-pm=on`. It requires `migratable=off`, honors
explicit masking, and blocks live migration even with invariant TSC masked.
TCG cannot provide this native path. The policy test exercises positive exposure,
masking, disabled cpu-pm, migratable profiles and actual migration refusal.

`make run` and the benchmark runners default to `QEMU_WAIT=auto`, selecting
MWAITX on this host and WAITPKG on hosts without MWAITX. QEMU requires the
selected feature at startup. Benchmark runs also check the guest's execution
qualification. Explicit feature masking belongs to the dedicated regression tests.

## Check the service path

Run these targets separately with KVM and the pinned QEMU fork.

```sh
make -j32 test-qemu-mwaitx
make -j32 test-mwaitx
make -j32 test-service-execution SERVICE_TEST_WAIT=mwaitx USER_TEST_CPU_PM=1
make -j32 test-service-execution SERVICE_TEST_WAIT=auto USER_TEST_CPU_PM=1
```

Require common TSC, CPL3 qualification and actual worker and dispatcher
attempts with no PAUSE fallback in the forced run. Exercise the
[masked fallback](intel-validation.md#checking-the-fallback) separately.
PCID availability is independent of MWAITX. Check the guest's boot log.

## Pinned performance protocol

Use exactly two vCPUs, sequential VMs and no concurrent build/stress. Example placements on a dual-LLC Ryzen 9950X are same-LLC `1,2`, split-LLC `1,9`, and SMT siblings `1,17`.
Helpers use `0,8,16,24`, excluding the vCPU cores and their siblings. These IDs are
host-specific; rediscover them after moving computers. Affinity prevents migration,
not unrelated host interrupts or execution. Require common-TSC/CPL3 qualification
and actual MWAITX attempts for every required-backend run.

```sh
make -j32 benchmark-userspace QEMU_WAIT=mwaitx \
  SYNC_BENCH_VCPU_CPUS=1,2 SYNC_BENCH_HELPER_CPUS=0,8,16,24
make -j32 benchmark-service QEMU_WAIT=mwaitx \
  SERVICE_BENCH_VCPU_CPUS=1,2 SERVICE_BENCH_HELPER_CPUS=0,8,16,24
```
