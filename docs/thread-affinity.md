# Thread CPU affinity

Tunix's native `TU_THREAD_AFFINITY` operation and libc
`pthread_setaffinity_np` / `pthread_getaffinity_np` select eligible CPUs for
threads in the calling process. They do not reserve CPUs or change scheduler
priority. These are native extensions, not POSIX-standard affinity interfaces.

Each process has an immutable allowed-CPU ceiling, initially all online CPUs.
Each thread's nonempty affinity mask must be a subset. Creating a thread or
forking copies the creator's current mask; fork preserves the process ceiling,
so a child may subsequently broaden its mask within that ceiling. Exec retains
both. Controlled service launch starts with the inherited process ceiling.
There is currently no userspace operation to change the ceiling.

## Native contract

`include/tunix/affinity.h` defines a fixed 40-byte request. GET returns the mask
and ceiling; SET requires a nonzero mask and a zero `allowed` field. CPU bits
outside the ceiling are rejected, not silently intersected. The native mask has
64 bits; the kernel currently supports at most 32 online CPUs.

An all-zero target selects the caller. Other targets require PID, TID, process
generation and kernel-thread incarnation. This reuses the existing **identity
record**, not CPU-clock permissions or clock-reference tokens. Even root cannot
target another process through this initial API. A pinned registry reference
keeps task and kernel-thread storage alive through the operation. Stale targets
return ESRCH; malformed identities return EINVAL; foreign processes return EPERM.

No user copy occurs with scheduler or task-membership locks held. SET completes
its checked input copy before mutation and has no output copy. GET is a snapshot
that a concurrent writer may supersede. Placement changes use the scheduler's
normal handoff: executing stacks never move, and timed waiters retire their old
CPU's timer before migration. A concurrent target exit may follow a successful
update; success does not promise the thread will execute again.

## Libc contract

`<sched.h>` supplies `cpu_set_t`, `CPU_SETSIZE=64`, and CPU_ZERO/SET/CLR/ISSET/
COUNT/EQUAL helpers. The native pthread wrappers require exactly
`sizeof(cpu_set_t)`. They return errno values directly and preserve `errno`.
Opaque pthread handles resolve through the libc registry; temporary references
prevent join/detach from reclaiming identity storage during resolution. A newly
created thread publishes its kernel identity before another thread uses it.

`make test-userspace USER_TEST_CPU_PM=1` on the AMD host checks actual RDTSCP CPU
placement, sleeping-sibling migration, thread/fork inheritance, distinct ceiling,
stale generations, foreign-process refusal, malformed requests and invalid
masks. Affinity readback alone is not placement or performance evidence.

## Future process management

The approved future `taskset` policy permits a UID to manage its own processes
and root to manage any process. It is not implemented yet. Before adding it,
define real/effective/saved-UID matching and credential-transition rules while
preserving capability confinement and delegated CPU ceilings. Explicit bounded
supervisor delegation can provide service placement separately. Neither clock
observation authority nor knowing a numeric PID grants scheduling authority.
