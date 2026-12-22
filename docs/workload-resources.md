# Application resource controls

Launch a build with a soft reclaim threshold and a shared limit of two
CPUs. Size suffixes `K`, `M` and `G` use powers of 1024.

```sh
workload run --memory-high 4G --cpu-quota 200000 --cpu-period 100000 -- make -j24
workload show 1234
```

`workload run` without options starts an ordinary application group.
Use `--account` to measure consumption without setting any limits.
Resource controls are opt-in. The normal desktop has no additional hard
memory, thread, IPC or CPU ceiling.

## Scope and admission

The existing [scheduler hierarchy](scheduler-interactive.md#cpu-local-workload-fairness)
groups user, login, application and job scheduling entities. A configured
application funds its entire subtree, including job groups, threads, child
processes and isolated workers. A supervisor can give a worker job its
own tighter limits. Neither exec nor a credential change starts a fresh budget.

| Entry point in `<tunix/workload.h>` | Contract |
| --- | --- |
| `tunix_workload_enter_limited` | A single-threaded launcher enters its application before exec. Its address space must be exclusive. Existing allocations keep their original owners. |
| `tunix_worker_spawn_limited` | Admit a [confined worker](confinement.md) as a new application or as a job in the current application. Admission precedes ELF loading. Failed preparation releases reservations. |
| `tunix_workload_resources` | Query by PID, or zero for self. Supply a zeroed request with version and size. Set process incarnation and group identity for a stable follow-up query. A changed identity returns `ESTALE`. |
| `workload show [PID]` | Show scheduler membership and the resource account when configured. Counters are independent observations. |

### Worker job budgets

Policies are immutable. `tunix_worker_spawn` and fork share the current
account. `tunix_worker_spawn_limited` uses the scheduler's two application
levels. A job is the leaf. Its descendants may continue to inherit that
job, including across process-group changes. A further attempt to create
an independent account there returns `EPERM`.

| Resource | When a worker has a job budget |
| --- | --- |
| Memory, IPC and tasks | Reserve against both limits. Failure at either releases the other reservation. A zero job limit still respects the application ceiling. |
| CPU | A common grant ends at the earlier period boundary. The worker waits if either budget is exhausted. Each group repays its own overruns. |
| Block I/O | All jobs share the application flow. Leave the job I/O weight zero or set it to the application's value. Other values return `EINVAL`. |
| Observation | Query the supervisor for the aggregate or the worker for its job. Counts overlap. A descendant's pages contribute once to each containing account. |

For example, an application with a 1 GiB ceiling can give each worker
a 256 MiB ceiling. Four workers cannot consume the full 256 MiB each
while the supervisor also owns memory. Workload membership grants no
device access or service capabilities.

## Limits and counters

Zero means no extra ceiling. The default weight is 100. Machine administration
authority is required to raise a weight above 100 or protect memory with
`--memory-low`. Ordinary users may reduce their own share.

| Option | Unit and effect |
| --- | --- |
| `--cpu-weight` | 1–10000, proportional share among competing CPU-local fair groups. Requires grouped EEVDF. |
| `--cpu-quota` | Microseconds of aggregate execution per period. At least 1000. May exceed the period on a multicore machine. |
| `--cpu-period` | 1000–1000000 microseconds. Defaults to 100000 with a quota. |
| `--tasks-max` or `--pids-max` | Total tasks, including preparation and pending retirement. Denied creation reports `EAGAIN`. |
| `--memory-low` | Best-effort protection from global background reclaim. Urgent reclaim can still make progress. |
| `--memory-high` | Background aging and reclaim from this application's own cache and anonymous pages. May be exceeded. |
| `--memory-max` | Reject reservations above the byte limit. Ordinary demand faults can first attempt local compression. |
| `--ipc-max` | Byte ceiling on shared objects, message storage, pipes and transport backing. These bytes also count toward memory. |
| `--io-weight` | 1–10000. Relative byte service among eligible requests on a contended device queue. |

`cpu_ns` counts execution paid by the participating threads, including
kernel time. Interrupts and blocked time do not spend the budget. CPU
grants last at most one millisecond and end at a tickless timer deadline.
Switching out returns unused runtime. Unavoidable overruns in kernel code
are repaid before returning to user mode. Sleeping for replenishment
holds no VM or service locks. Signals and return frames are rechecked.

### Physical ownership

`memory` measures accounted backing. `wired`, `compressed`, `cached` and
`ipc` can overlap. Adding them would count some pages multiple times.
Existing system-wide, per-UID, driver and VM budgets continue to apply.

| Storage | Who pays and when |
| --- | --- |
| Anonymous and huge pages | The allocating address space. A folio reserves its constituent pages together. Splits and physical migration preserve charges. COW charges the process making the copy. |
| Pageable shared memory | The creator funds physical pages even if a different process takes the first fault. Aliases and descriptor transfers do not reserve another copy. |
| Compressed backing | The original owner keeps the packed allocation and handle charge. Restore needs only the difference. A failed restore keeps the compressed bytes. |
| File data | First materialization pays until eviction or invalidation. Readahead carries the initiating account into the worker. |
| Locked mappings | The first locked alias adds the frame to wired bytes. The last unlock or unmap removes it. Permanent wired storage stays charged until retirement. |
| Page tables | Lower-level tables allocated under the policy remain charged to the address space until teardown. |
| Messages and rings | The creator or message sender pays for published storage. A receiver can release that storage after the original process exits. |
| DMA and GPU | The driver owns the device arena, scanout and provider reservations. Client mappings do not duplicate the charge. A quarantined grant retains its reservation. |

The account outlives its processes while resources remain. Counters reside
in the application account. Uncontrolled faults skip accounting. Reclaim
visits job-local lists in rotation. It releases the application cursor lock
before entering VM or file-cache code. The page daemon retires
the account after the last release, outside transport and cache locks.

### Block I/O

`io_read` and `io_written` count bytes accepted for block submission. They
exclude cache hits and include readahead. Merged requests retain a single
device command and attribute scheduling to the first page in the batch.

The [block ledger](storage.md) preserves flushes, direction changes,
overlapping writes, FUA and reserved progress. Within an ordinary run it
uses persistent finish times proportional to sector count divided by
weight. A bounded lookahead limits time under the device lock. Default
traffic retains constant-time FIFO dispatch. These weights provide local
competition on a shared queue. Separate NVMe queues can run in parallel
and have no global percentage guarantee.

## Verification

| Check | Coverage |
| --- | --- |
| `test-userspace` | Quota expiration without system calls, fork and job inheritance, slot refusal, nested periods, job admission and retirement, shared and compressed backing, memory locks, IPC failure and retirement |
| `test-fair-hierarchy` | Weighted and equal competition with 1, 8 and 32 workers |
| `test-block` | Cost by sector, weighted ordering, completion, cancelled tickets, queue growth, reserved work and fences |
| `benchmark-workload-fairness` | Production EEVDF guest, single-CPU competition with a separate CPU for background work |
