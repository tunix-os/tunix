# Asymmetric Hybrid OS Architectural Specification

This document defines the system boundaries, privilege separation, and execution contracts for TUNIX, an asymmetric monolithic/microkernel hybrid OS. The design pairs an in-kernel, unified storage and memory management subsystem with high-performance, userland I/O services driven by hardware-monitored asynchronous IPC.

---

## 1. System Boundary Breakdown

| Component / Subsystem | Execution Domain | Access & Privilege Model | Communication / Interconnect |
| --- | --- | --- | --- |
| **Thread Scheduler** | **Kernelspace (Ring 0)** | Full hardware privilege; manages thread control blocks (TCBs), core affinity, and timeslice donation. See scheduler documentation for details. | Direct kernel execution / Hardware APIC timers. |
| **Virtual Memory & Allocator** | **Kernelspace (Ring 0)** | Manages page tables, physical frame allocators, slab/buddy allocators. | Internal kernel function calls. |
| **VFS & Page Cache** | **Kernelspace (Ring 0)** | Owns unified page cache, dentry cache, inode tables, and file descriptor tables. | Internal kernel function calls. |
| **Filesystem Drivers** | **Kernelspace (Ring 0)** | Direct integration with VFS and Block layer (FAT32, ext2, etc.). | Internal kernel function calls. |
| **Block Drivers (NVMe, AHCI)** | **Kernelspace (Ring 0)** | Exclusive Ring 0 MMIO and kernel-managed DMA channels to physical storage. | In-kernel submission/completion rings; MSI-X interrupts. |
| **Platform Hardware Core** | **Kernelspace (Ring 0)** | PCIe root complex enumeration, IOMMU/SMMU programming, ACPI power/sleep states, CPU MSRs, frequency governors. | Direct hardware I/O instructions (`in`/`out`, MSR reads/writes). |
| **IPC Broker & Handshake** | **Kernelspace (Ring 0)** | Validates driver identity, constructs shared-memory rings, and assigns exclusive hardware grants. | Trap/Syscall setup interface (`sys_ipc_connect`, `sys_hw_grant`). |
| **Core Network Stack** | **Userland (Ring 3)** | Unprivileged service daemon executing full TCP/IP, UDP, routing, and socket abstraction. | Asynchronous shared-memory rings with client apps (`UMWAIT`/`MWAITX`). |
| **Network Interface Driver** | **Userland (Ring 3)** | Authorized driver process with direct, exclusive IOMMU-constrained MMIO access to NIC queues. | Direct hardware MMIO for TX/RX descriptors; IPC to Network Stack. |
| **GPU & Display Compositor** | **Userland (Ring 3)** | Driver process with direct MMIO to submit command buffers, parse shaders, and arbitrate displays. | Ring 3 shared memory for draw calls; direct hardware command rings. |
| **Peripheral Drivers** | **Userland (Ring 3)** | Sandboxed userland daemons (USB, Bluetooth, Audio, HID). | Message passing / shared memory rings mediated by driver framework. |
| **User Applications** | **Userland (Ring 3)** | Standard sandboxed processes without direct hardware privileges. | Async shared-memory rings to system daemons; system calls for VFS/memory operations. |

---

## 2. Core Subsystem Implementations

### Storage & Virtual Memory Integration

* **Unified Page Cache:** Keeping the VFS, filesystems, and block controllers inside Ring 0 prevents IPC round-trips for storage I/O. The filesystem maps logical file offsets directly into physical memory page frames held in the page cache.
* **Zero-Overhead Memory Mapping (`mmap`):** Page faults dereferencing memory-mapped files resolve entirely within the kernel's fault handler. The kernel reads block addresses directly through its native storage driver, executes the DMA transfer, populates the frame, and returns to user execution without synchronous userland messaging loops.
* **Native Bootstrapping:** The kernel accesses NVMe/SATA storage directly at boot, eliminating the requirement for userland ramdisk pivoting to mount the root filesystem.

### Userland Hardware-Accelerated I/O (NIC, GPU, etc.)

* **The Registration & Grant Handshake:**
1. During initialization, an authorized userland driver daemon sends a signed manifest to the kernel via `sys_hw_grant(device_id, credentials)`.
2. The kernel verifies process credentials, asserts exclusive reservation of the device, and programs the **IOMMU (Intel VT-d / AMD-Vi)** with dedicated page tables that restrict the device's DMA boundaries strictly to the driver’s allocated physical memory buffers.
3. The kernel maps the peripheral's MMIO register space directly into the driver’s Ring 3 virtual address space with uncacheable (`UC`) or write-combining (`WC`) memory attributes.


* **Direct Hardware Multiplexing:**
* **Networking:** Applications do not access raw NIC rings. They write network payloads into shared-memory buffers monitored by the Userland Network Daemon. The daemon runs the TCP/IP stack, constructs packet headers, and writes descriptors directly to hardware MMIO.
* **Graphics:** Applications push render commands into shared rings connected to the Userland GPU Driver/Compositor, which validates batches, manages VRAM buffers, and submits commands directly to the GPU's hardware command processor.

---

## 3. IPC Architecture & Hardware-Monitored Synchronization

Inter-Process Communication is split cleanly into a **kernel setup plane** and a **zero-copy userland data plane**.

```
  [ Producer Application ]                          [ Userland Driver / Daemon ]
             │                                                    │
             │── (1) Atomic Write to Shared Ring Buffer ─────────>│
             │                                                    │ (Active UMWAIT/MWAITX)
             │── (2) Cacheline Invalidation Event ───────────────>│ (Wakes within 40-100 cycles)
             │                                                    │
    [ If Ring Full / Timeout ]                          [ If Queue Idle ]
             │                                                    │
             └── (3) sys_directed_yield(daemon_pid) ─────────────>└── (Processes batch, resumes wait)

```

### Protocol Mechanics

1. **Channel Setup:** The kernel mediates connection establishment via a system call, allocating a shared-memory pool (lockless single-producer/single-consumer or multi-producer/single-consumer ring buffer) mapped into both the application and the target service daemon.
2. **Data Transfer:** The producer writes data and updates the tail pointer using atomic operations with acquire/release memory semantics (`std::atomic::store(std::memory_order_release)`).
3. **Hardware-Assisted Signaling (`WAITPKG` / `MWAITX`):**
  * The consumer monitors the queue's head/tail pointer cacheline using `UMONITOR` (Intel/AMD Zen 5+) or `MONITORX` (AMD Zen).
  * The consumer enters a low-power, pipeline-halted wait state using `UMWAIT` or `MWAITX`. In the lightweight `C0.1` state, execution unit pipeline slots are released to sibling SMT threads while unhalt latency drops to **40–100 clock cycles** upon cacheline invalidation.
4. **No-Privilege Fast Path:** In steady-state operation, thousands of IPC transactions execute with **zero system calls, zero kernel context switches, and zero TLB invalidations**.

---

## 4. Dynamic Scheduling & Directed Yield Architecture

Because the system hosts more concurrent services (NIC driver, IP stack, GPU compositor, USB/audio daemons) than available physical hardware threads ($M > N$), static core pinning is disallowed. All applications and service daemons belong to a unified, fully preemptive dynamic scheduling pool.

To prevent pipeline stalls and starvation during IPC, the scheduler relies on **speculative hardware monitoring backed by kernel-level timeslice donation (Directed Yielding)**.

```
┌───────────────────────────┐                 ┌───────────────────────────┐
│   Producer Application    │                 │   Consumer Service Daemon │
└─────────────┬─────────────┘                 └─────────────┬─────────────┘
              │                                             │
      (1) Write to Ring                                     │
              │                                             │
      (2) UMWAIT / MWAITX                                   │
          [Bounded TSC Deadline]                            │
              │                                             │
      [ Deadline Expires ]                                  │
              │                                             │
      (3) sys_directed_yield(daemon_pid)                    │
              │                                             │
              ├─────────── [ In-Kernel Scheduler ] ─────────┤
              │            Transfers Remaining Quantum      │
              ▼            Direct Context Switch            ▼
       (Puts App to Sleep) ─────────────────────────> (Runs Daemon Immediately)
                                                            │
                                                    (4) Drains Ring Buffer
                                                            │
                                                    (5) Reciprocal Yield or
                                                        UMWAIT for next batch

```

### IPC Synchronization Lifecycle under Contention

#### 1. Speculative Hardware Wait (Userland Fast Path)

When an application enqueues work into a service's shared-memory ring:

* The application reads the CPU Time Stamp Counter via `RDTSC` / `RDPRU` and computes a hard deadline:

$$\text{Target TSC} = \text{Current TSC} + \Delta_{\text{speculate}}$$


* $\Delta_{\text{speculate}}$ is configured to a tight threshold (typically **200 to 500 nanoseconds** / roughly 500–1,500 clock cycles).
* The application sets up an address monitor via `UMONITOR` / `MONITORX` on the ring buffer's completion/acknowledgment cacheline and halts pipeline execution using `UMWAIT` (in `C0.1` low-power state) or `MWAITX`.
* **Fast-Path Scenario:** If the target service daemon is concurrently running on another CPU core or an SMT sibling, it processes the request and invalidates the cacheline within 50–100 cycles. The application wakes up instantly and continues execution with **zero system calls**.
* This system should be configured / tied into the kernel's scheduler, which is already a highly scalable design with deadlines

#### 2. Speculation Expiry & Directed Yield (Kernel Fallback)

If the queue is not acknowledged and the TSC deadline expires, the consumer is presumed descheduled or waiting in a runqueue.

* The application skips standard spin-polling and immediately issues the fallback syscall:
```c
sys_directed_yield(pid_t target_pid, uint32_t flags);

```

* Note: the application needs an atomic verification that the ring's unserviced counter is still non-zero to eliminate race conditions where the daemon serviced the request right as the hardware timeout tripped.

#### 3. In-Kernel Timeslice Donation Mechanics

Upon receiving `sys_directed_yield`:

1. **Target Runqueue Search:** The scheduler locates the Thread Control Block (TCB) of `target_pid`.
2. **Execution State Check:**
* **If `target_pid` is already running on another core:** The scheduler returns immediately or puts the calling thread into a lightweight scheduler wait queue pending an event, preventing CPU waste.
* **If `target_pid` is in a runnable state (waiting on a runqueue):** The scheduler bypasses normal round-robin or priority queue selection.


3. **Timeslice Transfer:** The calling thread donates the remainder of its current execution quantum directly to `target_pid`.
4. **Direct Context Switch:** The scheduler removes `target_pid` from its current runqueue and context-switches directly into it on the **current CPU core**. This preserves cache warmth, as the target service immediately accesses the shared-memory ring buffer that the caller just modified.

#### 4. Transitive Timeslice Donation (Cascading Yields)

For multi-hop service architectures (e.g., `Client Application` $\to$ `Userland TCP/IP Stack` $\to$ `Userland NIC Driver`):

* If Thread A donates its timeslice to Thread B (the network daemon), and Thread B discovers it must push raw descriptors to Thread C (the NIC driver) which is also preempted, Thread B invokes `sys_directed_yield(Thread_C_PID)`.
* The kernel resolves the chain transitively: Thread A's original donated budget carries over to Thread C. The scheduler limits transitive yield depths (maximum 3 hops) to avoid priority inversion cycles and recursive scheduling deadlocks.

### Anti-Abuse and Starvation Protections

* **Strict Budget Deduction:** A thread cannot gain infinite CPU time by constantly yielding to a collaborator. When Thread A donates its quantum to Thread B, the consumed cycles are charged against Thread A's overall CPU accounting. Once Thread A's base scheduling allowance is depleted, it cannot execute further directed yields until the next epoch replenishment.
* **Preemption on Quantum Depletion:** If a service daemon exhausts the donated timeslice without finishing its ring processing, the kernel preempts it normally and places it at the front of that priority tier's runqueue, preventing it from holding the CPU indefinitely.
* **Reciprocal Yielding:** Upon clearing its ingress ring, the service daemon inspects the ID of the thread that yielded to it. If work is complete, the daemon can invoke `sys_directed_yield(caller_pid)` to immediately return execution back to the client application without waiting for a scheduler re-balance.

---

## 5. Failure Isolation & Crash Recovery Matrix

| Crashed Component | Impact Radius | Recovery Procedure |
| --- | --- | --- |
| **Userland Network Stack / NIC Driver** | Dropped in-flight connections; temporary loss of network I/O. | 1. Kernel traps process termination.<br>

<br>2. Kernel triggers **PCIe Function-Level Reset (FLR)** on the NIC to clear active DMA engines.<br>

<br>3. Kernel tears down and resets IOMMU mappings.<br>

<br>4. Service manager respawns daemon; hardware re-granted. Machine remains online. |
| **Userland GPU Driver** | Display freezes momentarily; running 3D contexts reset. | 1. Kernel detects process failure; resets GPU engine via PCIe bus command.<br>

<br>2. Compositor/Driver restarts; displays re-initialize without crashing OS core. |
| **User Application** | Localized to process memory space. | Standard process cleanup; shared-memory rings unmapped and closed. |
| **Kernel Filesystem / Storage Driver** | Fatal system halt (Kernel Panic / BSOD equivalent). | Controlled crash dump to non-volatile storage; defensive asserts prevent silent data corruption on disk. |

