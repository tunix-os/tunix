# Userspace programming guide

Tunix runs static and dynamically linked x86-64 ELF programs in ring 3.
Init is PID 1 and adopts orphaned children. The kernel owns address spaces,
credentials, descriptors and task lifetimes. Libc supplies the POSIX-facing
interfaces and can dispatch operations to a userspace service through an
authorized shared mapping.

## Building and starting programs

Use `make userspace` to build the bundled runtime and programs, `make run`
for the embedded BusyBox system, or `make demo` for a disk-root login.
GRUB loads the kernel and embedded init. Subsequent exec resolves paths in
the process mount namespace. See [disk executable loading](disk-exec.md)
and the [runtime linker](runtime-loader.md) for image lifetime and DSO loading.

Build external programs with the [Tunix SDK](ports.md) so the startup code,
target libraries and ELF shadow-stack properties match the native execution
contract. `USER_ISA_FLAGS` in `mk/userspace.mk` sets the shared compiler baseline
for applications, services and bundled drivers. Optional instruction paths
still require runtime capability checks. Native pthreads use [qualified hardware waits](synchronization.md).
Ordinary exec starts an application with its process credentials. Privileged
service roles and device grants require [controlled launch](service-identity.md).

## Find an interface

| When you need to… | Read |
| --- | --- |
| Start a child, handle a signal or collect exit status | [Process lifecycle](process-lifecycle.md), [POSIX spawn](spawn.md) |
| Map memory or size a main, pthread or shadow stack | [Address spaces and stack protection](process-address-space.md) |
| Create threads, synchronize or prepare library state for fork | [Pthreads and fork lifecycle](pthread-runtime.md) |
| Set resource limits, arm a timer or interpret CPU usage | [Process limits and timers](process-limits.md), [process accounting](process-observation.md) |
| Allocate memory, use stdio or convert numbers and dates | [Libc runtime](libc-runtime.md), [portability interfaces](libc-portability.md) |
| Submit file I/O or change a process mount view | [File I/O and mount views](userspace-io.md) |
| Transfer descriptors or size a message queue | [IPC contracts](ipc.md), [IPC resource limits](ipc-sizing.md) |
| Implement a service or consume a device interrupt | [Native services](native-services.md), [checked copies](checked-copy.md), [driver IRQ API](device-contract.md#userspace-driver-irq-api) |

## Validation

`make test-userspace` boots a dedicated KVM self-test guest. It exercises
fork/exec and reap, concurrent VM faults, signal delivery and return, thread
lifecycle, register preservation and driver IRQ notification. Use
`make test-userspace USER_TEST_CPUS=16` for SMP stress on a suitable host.
The individual guides identify focused tests for each interface.
