# Architecture and ownership map

Firmware and GRUB load the kernel. Architecture code establishes paging, interrupts, clocks and CPU state before starting the scheduler. The first authenticated init comes from the embedded image. When a disk becomes root, the embedded tree remains accessible at `/recovery`.

Use this map to find the code responsible for a change. For the reasons behind the kernel/service split, see [project priorities](design.md#project-priorities).

| Layer | Main source | Ownership boundary |
| --- | --- | --- |
| CPU and VM | kernel/arch/x86_64, kernel/mm | Page/state transitions require CPU capability checks and completed invalidation. |
| Tasks and waits | kernel/proc, kernel/irq | Scheduler owns runnable state; wakeups do not grant extra execution budget. |
| Files and storage | kernel/fs, kernel/block, kernel/drivers | Owning paths/descriptions outlive names; buffers outlive confirmed I/O retirement. |
| Hardware authority | kernel/device, kernel/iommu, kernel/firmware | Whole-group admission, reviewed handoff and retained fault containment precede DMA. |
| Services | kernel/ipc, kernel/tty, userspace/services | Kernel controls identity and mappings; providers implement bounded protocols. |
| [Audio](audio.md) | userspace/audio, userspace/services/audio, userspace/drivers | The mixer handles streams and routes. Driver processes bridge hardware clocks to shared queues. The kernel retains device assignment and DMA retirement. |
| Application runtime | userspace/libc, userspace/ldso, include/tunix | Native ABI and explicit source-port adapters preserve syscall authority. |

## Rules that cross subsystem boundaries

| When you… | What to preserve |
| --- | --- |
| Call a backend or service | Pin the object under its short metadata lock, then release the lock before I/O or RPC. Check credentials, descriptor rights, namespace policy and service incarnation independently of the pin. |
| Publish or withdraw an object | Prepare resources first and revalidate identity and revision at commit. Failed preparation exposes no partial authority. Close admission before draining accepted users. |
| Lose a completion | Establish the outcome before retrying. If hardware retirement is uncertain, retain the DMA backing. |
| Enter a namespace | Path visibility changes. Existing descriptors keep their rights. |
| Start a worker | [Confinement](confinement.md) limits authority before entry. [Workload budgets](workload-resources.md) bound consumption independently. Charge shared storage once to its owner. |
| Map service data or adapter code | Treat shared headers and pointers as untrusted data. The application selects its adapter, pins the code while in use and retires it after quiescence. |

Follow the [subsystem guides](index.md) for lock order, limits and tests.
