# POSIX and System V IPC resource limits

## POSIX and System V IPC sizing

POSIX message queues accept a 255-byte name component after the leading slash.
The kernel allocates name entries and actual messages on demand. Messages of
the same priority retain FIFO order. Failed receive copyout leaves the message
available to a later caller.

| POSIX queue control | What it counts | Default or ceiling |
| --- | --- | --- |
| `fs.mqueue.msg_default` | Slots per new queue | 10 |
| `fs.mqueue.msgsize_default` | Bytes per message in a new queue | 8 KiB |
| `fs.mqueue.queues_max` | Queues admitted under ordinary creation policy | 256 by default |
| `fs.mqueue.msg_max` | Requested slots per queue | Administrator ceiling: 65,536 |
| `fs.mqueue.msgsize_max` | Requested bytes per message | Administrator ceiling: 16 MiB |
| `RLIMIT_MSGQUEUE` | Reservation charged per real UID, including administrators | 819,200 bytes by default |

The reservation covers the configured payload capacity and one ordering record
per potential message. An unlinked queue retains this reservation until its
last descriptor or notification reference retires.

System V message queues use a demand-allocated ID and key registry and index
actual messages by type. Unqualified receives use arrival order. Qualified
receives preserve FIFO order within a type, including when selecting the lowest
type below a negative selector. Failed copyout leaves the message queued.

| SysV queue control | Resource | Default |
| --- | --- | --- |
| `kern.sysv.msgmni` | Live queues | 32,000 |
| `kern.sysv.msgmax` | Maximum bytes per message | 8 KiB |
| `kern.sysv.msgmnb` | Initial byte limit per queue | 16 KiB |

The queue byte limit also bounds the number of messages, including empty ones.

Queue owners can change `msg_qbytes` with `IPC_SET`; exceeding the current
system default requires machine-administrator authority. `IPC_RMID` withdraws
both registry keys and wakes waiters. Outstanding operations keep the old queue
alive until they release it.

### System V semaphore limits

Sets and registries allocate on demand. The defaults match Linux.

| Control | Resource | Default |
| --- | --- | --- |
| `kern.sysv.semmni` | Live sets | 32,000 |
| `kern.sysv.semmsl` | Members per set | 32,000 |
| `kern.sysv.semmns` | Members across all sets | 1,024,000,000 |
| `kern.sysv.semopm` | Operations per atomic submission | 500 |

The 16-bit `sem_num` field can address 65,536 members, which bounds the
configurable set size.

Batches journal only their own operations and replay that journal in reverse
when a submission fails or must wait. The set lock covers tentative changes
and rollback. Scratch and newly needed undo records are prepared outside that
lock. `SEM_UNDO` tracks touched members in sparse per-process records.
Fork starts without undo records, exec retains them, and process exit visits
only its own records. Removal withdraws the ID and key, wakes waiters, and
detaches undo records without applying adjustments to the removed set.

Timers, message queues and asynchronous file I/O share a private
`SIGEV_THREAD` delivery queue. The
kernel enqueues an image-bound token using storage reserved at registration.
It wakes one libc receiver without using an application signal number or
allocating at expiry. Queue reads return tokens directly. Timer deletion and
queue withdrawal release libc registrations through the same queue.

Libc starts a receiver on demand and retires it when registrations empty. The
receiver does not extend process lifetime. Each notification runs in a detached
pthread with attributes and a signal mask copied at registration. Running
callbacks may finish after withdrawal or deletion. Applications own their
callback code, argument and any caller-supplied stack through completion.
Fork drops the inherited registry. Exec drops the old image's pending tokens.
Distinct `CLONE_VM` processes require separate libc runtimes for callbacks.

References: [alarm(2)](https://man7.org/linux/man-pages/man2/alarm.2.html) and
[setitimer(2)](https://man7.org/linux/man-pages/man2/setitimer.2.html).
