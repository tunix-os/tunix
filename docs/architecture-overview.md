# Architecture and ownership map

The [project priorities](design.md#project-priorities) target desktop performance,
scalability and practical low-overhead security. Hybrid boundaries are deliberate
performance experiments, not a requirement to minimize kernel functionality or
maximize isolation at any cost.

Boot firmware/GRUB loads the kernel. Architecture code establishes protected
higher-half paging, interrupts, clocks and CPU state before scheduler/process
startup. Initial authenticated init comes from embedded backing; an admitted ext2
root supplies normal programs while the embedded tree remains at /recovery.

| Layer | Main source | Ownership boundary |
| --- | --- | --- |
| CPU and VM | kernel/arch/x86_64, kernel/mm | Page/state transitions require CPU capability checks and completed invalidation. |
| Tasks and waits | kernel/proc, kernel/irq | Scheduler owns runnable state; wakeups do not grant extra execution budget. |
| Files and storage | kernel/fs, kernel/block, kernel/drivers | Owning paths/descriptions outlive names; buffers outlive confirmed I/O retirement. |
| Hardware authority | kernel/device, kernel/iommu, kernel/platform | Whole-group admission, reviewed handoff and retained fault containment precede DMA. |
| Services | kernel/ipc, kernel/tty, userspace/services | Kernel controls identity and mappings; providers implement bounded protocols. |
| Application runtime | userspace/libc, userspace/ldso, include/tunix | Native ABI and explicit source-port adapters preserve syscall authority. |

## Rules that cross subsystem boundaries

Pin an object under its short metadata lock, then release that lock before backend
I/O or service RPC. A retained pointer is not authority: credentials, descriptor
rights, namespace policy and exact service incarnation still apply.

Prepare resources before publication. Revalidate identity/revision before commit;
failed preparation must not expose partial authority. Withdrawal closes admission
before draining accepted users. Unknown completion is not permission to retry;
uncertain hardware retirement retains backing rather than recycling DMA storage.

Namespace entry changes pathname visibility, not existing descriptor rights.
Shared memory carries data, not executable callbacks or trusted client pointers.
Loadable adapter code is explicitly selected by the application, pinned while in
use and retired after quiescence. Providers cannot inject it into clients.

Use the linked subsystem contracts on the [main page](index.md) for exact limits,
lock orders and tests. This overview intentionally avoids duplicating ABI layouts.
