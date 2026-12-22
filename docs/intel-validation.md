# Intel host and WAITPKG checks

Check `lscpu`, access to `/dev/kvm` and the features exposed by the pinned
QEMU build. Keep at least two guest CPUs so the service has a peer that
can make progress during a brief wait.

```sh
make -j32 test-service-execution SERVICE_TEST_WAIT=waitpkg USER_TEST_CPU_PM=0
make -j32 test-service-execution SERVICE_TEST_WAIT=auto USER_TEST_CPU_PM=0
```

Require a common TSC, qualified CPL3 execution and actual WAITPKG attempts
by workers and dispatchers with zero PAUSE fallbacks in the forced run.
AUTO can park contended mutexes without issuing UMWAIT.
See [operation selection](synchronization.md#testing-hardware-waits).

## Checking the fallback

Use this functional regression on either vendor. Exclude it from performance
comparisons.

```sh
make -j32 test-service-execution SERVICE_TEST_WAIT=auto USER_TEST_CPU_PM=0 \
    USER_TEST_CPU=host,migratable=off,mwaitx=off,waitpkg=off
```

Check that hardware attempts disappear and that waits and wakeups still
complete. Keep each run's affinity and counters separate. On a four-core
single-LLC machine such as the N100, CPUs 1 and 2 can host the vCPUs with
helpers on 0 and 3. Check the actual CPU layout first.
