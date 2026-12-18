# Core services and libc integration audit {#core_integration_audit}

Reviewed at `435770c`, after the multi-user, storage administration and package
manager waves. The question was whether independently added policies compose,
who owns each operation, and what an ordinary desktop workload pays for it.
The [earlier audit](service-authority-audit.md) covers the origins and detailed
lifetimes of the shared bindings. This review follows their current consumers.

## Implementation after the review

The findings below describe the reviewed revision. Signed account writers now
retain root DAC with explicit exec and machine-administration ceilings. Init
tracks exact admitted VT sessions across provider replacement. Controlled scopes
and listeners have role-specific discovery budgets. See the [account
guide](multi-user.md) and [service identity](service-identity.md).

After Unix streams joined the built-ins, one descriptor cache replaced the
per-adapter rows. See [the current measurements](dbus-validation.md).
Stdio releases its registry before
waiting on streams. Account status and roster reads copy no database and open
no setup file. Filesystem publication holds a writer gate while readers can
observe the previous complete revision. See [libc streams](libc-portability.md)
and [service dispatch](service-dispatch.md).

Record locks index ranges and wait channels by inode. PTY owners arm shared
clients before sleeping. The package tool batches destination directory fences.
In the production replay function, publishing 192 siblings required two
directory fences including the parent of the new directory, down from 193.
Spreading them over 13 nested directories required 21, down from 205.
The host replay fixture checks interruption on both sides of every batch fence.
See [VFS](vfs.md), [PTYs](pty.md) and [tpkg](tpkg.md).

### Measured effects

The comparison used revision `435770c` and the updated tree, with sequential
BIOS/KVM guests on the Ryzen 9950X. Both used ext2 on AHCI, two vCPUs pinned
to host CPUs 1 and 2, helpers on 0/8/16/24, and non-LTO builds. Services ran
under the normal scheduler. Each cell gives the median of three runs at the
specified percentile. These are guest workload measurements.

| Workload | Percentile | Before | After |
| --- | --- | ---: | ---: |
| Open and close an unrelated stream during a flush blocked for 30 ms | p50 | 30.04 ms | 19.6 µs |
| Account status during continuous group edits | p95 | 1.88 ms | 109 µs |
| Session roster during the same edits | p99 | 1.89 ms | 147 µs |
| Password verification with no concurrent edits | p50 | 14.53 ms | 14.72 ms |
| One-byte PTY round trip after 10 ms idle | p50 | 485 µs | 12.7 µs |
| Continuous 256-byte PTY round trip | p50 | 15.5 µs | 15.2 µs |
| One-byte ext2 read followed by one-byte write | p50 | 10.12 µs | 10.21 µs |

Status and roster runs sampled 256 RPCs each. Authentication used 40 real
nonroot password verifications per run at cost 5. When an edit won every
revision race, all 40 returned `ESTALE` in both versions. Detached-stream
opening used 12 trials per run, and PTY tests used 64. The negative-cache
instruction change alone improved a pinned host cache-hit microbenchmark from
11.0 to 1.7 ns; the end-to-end ext2 measurement shows no corresponding file
throughput gain. Buffered output also showed no speedup (48 to 53 ns/byte).
Low-occupancy lock/unlock pairs on independent inodes took about 2 µs on
either version. With 1,024 live ranges on an unrelated inode, the median
lock/unlock pair fell from 3.91 to 1.91 µs. Same-inode contended median
latency was 3.12 to 3.47 µs. These measure syscall latency; the benchmark
does not separately time IRQ-disabled sections or count scheduler wakeups.

The BIOS and UEFI login tests restarted the account provider while four
authenticated VTs remained active and compared every roster entry afterwards.
The supervised discovery test fills all 16 ordinary scopes and 64 listeners,
holds two retired user-role scopes through final close, and checks refusal and
recovery at the role limit. The native PTY suite exercises first-byte wake and
unacknowledged read-lease expiry. Required MWAITX, AUTO, and feature-masked
service execution passed on AMD KVM.

## Boundaries worth keeping

| Operation traced | Where the decision belongs | Where the work actually runs |
| --- | --- | --- |
| Login, account lookup and shell launch | The caller's mount namespace supplies public names. The signed account provider checks its canonical records. The kernel owns numeric credentials, controlling TTY and login identity. | An init-started worker closes the conversation, installs groups and all real/effective/saved IDs, and executes the shell. Regular file, terminal and network I/O proceeds independently of authentication. See `userspace/services/user/login.cpp` and `kernel/proc/credentials.cpp`. |
| Disk administration and ordinary reads | Init enrolls kernel grants. Storage policy limits operations. Account policy gets a kernel-made requester proof tied to the broker image. The kernel narrows extent, partition revision, descriptor rights and media ownership. | The issued FD goes directly to VFS/cache/block. An already issued descriptor retains its original grant across broker replacement. A mount needs a separate namespace capability. See `kernel/sys/storage.cpp`, `kernel/sys/mount.cpp` and `userspace/services/storage/runtime.cpp`. |
| PTY, input and network traffic | The kernel binds endpoints, validates descriptor rights, and handles withdrawal or provider loss. Input interpretation, line discipline, screen state and socket protocols belong to userspace. | Eligible libc calls use shared pages. Direct dispatch distinguishes an operation rejected before effects from an unknown completion. Network owner threads use bounded work turns and can migrate. NIC rings stay with the driver under its device grant. See `kernel/ipc/service_bindings.cpp`, `userspace/libc/service_dispatch.hpp` and `userspace/services/network/runtime/service.hpp`. |
| Package installation and SQLite WAL | An ordinary administration tool owns repository trust, conflict resolution and staged intent. Kernel VFS owns byte-range locks, shared mappings and filesystem synchronization. | SQLite and the installer use regular file operations. Readers and the single package writer have distinct access paths. Keep package policy in the tool. See `userspace/tools/tpkg/{main,transaction}.c` and `kernel/fs/record_locks.cpp`. |
| Portable libc functions and asynchronous signals | CPU and clock qualification belongs to the kernel. The image loader/libc can select an implementation once. Process timer expiry needs a kernel owner that can deliver a signal to a blocked process. | IFUNC memory routines use the admitted CPU features. Fast clocks read their qualified shared page with checked copy and fallback. ITIMER_REAL uses a per-process timer and disarms under its own control mutex. See `userspace/libc/{memory,fast_clock}.cpp` and `kernel/proc/interval_timer.cpp`. |

### Fork, exec and provider replacement

An ordinary fork inherits a weak network-provider identity and a filesystem
view. The child must enroll its own direct I/O bindings. A separate process
sharing the address space through CLONE_VM causes the parent bindings to be
retired before sharing. Threads within a process continue to use the shared
address space. Libc fork disables inherited loadable adapter registrations and
holds their code pins. Kernel revocation also covers programs that issue raw
syscalls. Credential changes govern future opens while existing file
descriptions retain their granted rights.

Provider restart updates the supervised discovery directory. Connections and
socket descriptions already bound to an incarnation keep that identity. A
storage data FD can remain useful after broker exit because its backing and
rights live in the kernel. A socket whose protocol owner died cannot continue
its TCP conversation. Both behaviors follow from resource ownership. See
`kernel/proc/userspace.cpp` (`create_child`, `execute_image`),
`kernel/ipc/services.cpp` (`replace_service_scope`), and
`userspace/libc/service_adapters.cpp`.

## Correctness and availability priorities

1. **Define a durable authority ceiling for the privileged account service.**
   `service_policy.cpp` launches it as UID 0 for account-file DAC. Storage and
   mount grant creation exclude active roles other than init. Global sysctl
   writes and reset/shutdown check effective UID and capability mode. The account
   service stays outside capability mode for its filesystem work. Moreover,
   ordinary committed exec clears the active role and preserves ordinary root
   credentials. A restriction expressed only as a negative test of the active
   role ends at that transition. These are different answers to what the same
   privileged service may administer. Root DAC over system files is itself a
   broad, deliberate trust decision.

   Specify which ambient operations are intended for this role. For a dedicated
   account writer, restrict image replacement or preserve a non-widening
   process ceiling across it, and share a cold-path predicate for global
   administration where policy agrees. Keep account-file access and previously
   delegated descriptors explicit. Test the allow/deny matrix for ordinary
   root, init, the account writer and a confined process, including failed
   and successful image transitions. This finding follows kernel admission
   and lifecycle code. The guest qualification below exercised normal service
   behavior. Sources are `kernel/security/service_policy.cpp`,
   `kernel/proc/userspace.cpp` (`execute_image`), `kernel/sys/syscall.cpp`,
   `kernel/sys/mount.cpp` and `kernel/sys/storage.cpp`.

2. **Clarify whether account administration is root-equivalent.**
   A verified member of `admin` can authorize password resets. The password
   publication path has no target-UID ceiling for a delegated edit, including
   root. Protecting system IDs against rename/delete in `Database` does not
   constrain those resets. The invoking process retains its numeric UID, but
   the authority to change credentials used by a later login is powerful.
   This matters on installations whose first-boot policy locks direct root
   login. The adopted policy designates `admin` as the
   machine-administrator group. The [account guide](multi-user.md) records its
   authority over system and human accounts. See `userspace/services/user/{runtime,auth,database}.cpp`.

3. **Make roster reconciliation survive a transient RPC failure.**
   Init's `Manager::retire` drops a failed connection or logs “deferred”.
   `collected` then erases the console incarnation. The manager retains no
   pending close. Restoration of a live console is also attempted once on
   provider startup. A stale entry can appear in `who`. Persistent missed
   closes can retain obsolete entries in the demand-allocated roster.
   The roster is observational, and a stale entry alone conveys no credentials.
   Reconcile exact incarnations on the existing maintenance tick. Coalesce
   idempotent work and keep bounded state, for example by comparing the live
   console set against the provider roster. Test interrupted close and restore
   with a healthy provider on the next tick. Separately, the three-start budget
   counts successful starts across the boot. Document that lifetime policy or
   reset the backoff after a sustained healthy interval. See
   `userspace/init/login.cpp` and `userspace/services/user/sessions.cpp`.

4. **Reserve service discovery capacity for critical restart.**
   Controlled launches and ordinary scope creation both call the same
   `charge(uid, true)`. Its limits are 16 live scopes system-wide and four per
   UID. Replacement creates a fresh scope while an old directory can still
   retain its predecessor. The role instance budget can admit a replacement
   that the independent discovery budget then refuses. Multiple NICs share
   the same driver UID. Preserve the private IPC quota and account separately
   for supervised scopes, including overlapping retirement. A test should
   occupy the ordinary budget and verify that a critical replacement can
   publish while old endpoints retain their original identities. See
   `kernel/ipc/services.cpp` and `kernel/security/service_policy.cpp`.

## Steady-state costs and scaling

| Path | Evidence at the reviewed revision | Change and acceptance measure |
| --- | --- | --- |
| Ordinary libc read/write | The built-in dispatcher visits terminal, stream and socket rows. A previously rejected FD still executes an atomic read-modify-write on each row's attempted bit. Disassembly of the built SDK libc shows `lock cmpxchg` before the test of the old bit. The generic and socket-message dispatchers reserve 24,960 and 8,320 bytes of TLS respectively. Both cover sockets. That is 33,280 bytes of TLS extent per thread before the rest of libc. | First add a read-only negative-hit check, retaining atomic claim on first probe for signal reentry. Share the socket cache across scalar and vectored calls. Compare small regular-file I/O, direct sockets, mixed FD reuse and per-thread TLS extent. Preserve inert fork mappings and unknown-completion rules. See `userspace/libc/{service_dispatch.hpp,service_dispatch.cpp,socket_direct.cpp}`. |
| Stdio concurrency | `flush_prompts` and `fflush(NULL)` hold the global stream registry while acquiring individual streams and performing output. An unrelated pipe or terminal writer can delay stream creation. Explicit `flockfile` followed by stream creation also gives the reverse of the registry-to-stream acquisition order. | Pin stream lifetimes under the registry, release it, then flush individual streams. Keep fork's deliberate freeze separate. Check progress of an unrelated opener during a blocked flush, explicit nesting, close, and fork. See `userspace/libc/stdio.cpp`. |
| Account and roster queries | Before branching by operation, each executed request copies a 364,560-byte `Database` under the account mutex and checks the first-boot file. A worker wipes the entire copy afterward. Even status and roster calls pay this cost. Mutations also hold this mutex through home preparation and synchronized projection writes. | Separate cheap reads first. Snapshot only the account, group and revision evidence needed for authentication. Preserve serialized publication and final revision checks. Compare status/roster latency during an account edit. See `userspace/services/user/{runtime,store}.cpp` and `database.hpp`. |
| POSIX locks for independent databases | Lock conflict scans and deadlock detection run under a single IRQ-masked gate. Every successful update increments one global sequence and wakes all waiters, including waiters for unrelated files. The active-prefix optimization and the zero-activity close fast path already help. | First measure unrelated SQLite writers, wakeups per acquisition and long IRQ-off intervals. Index ranges/wakeups by inode if contention warrants it. Keep cross-inode owner dependencies for deadlock detection and the existing close/exec semantics. See `kernel/fs/record_locks.cpp`. |
| Idle interactive PTYs | A lane with no shared clients can park indefinitely. A lane with attached shared clients scans, tries brief waits and eventually uses a one-millisecond kernel wait. That cost follows populated lanes even for idle shells. | Measure idle wakeups and first-character latency with multiple PTYs. Evaluate an armed, owner-level notification with a rescan before sleep. Keep untrusted clients from controlling another client's completion or permanently suppressing progress. See `userspace/services/terminal/pty.cpp` and `kernel/tty/service.cpp`. |
| Network owner growth | Six cross-owner queue matrices are allocated at startup. Each allocates one SPSC queue per ordered pair of workers. At the 16-worker ceiling those six matrices account for 1,536 queues. Packet publication requires no allocation. | Retain the simple lanes at desktop worker counts. Before raising the ceiling, measure allocated bytes, empty-lane scans and throughput with sparse and dense traffic. Consider sparse lanes only if those measurements justify them. See `userspace/services/network/owner_matrix.hpp` and `runtime/service.hpp` in that directory. |
| Large package transactions | Staged payload bytes are synchronized before committing intent. Publication then synchronizes the destination directory per path, including already-published files during replay. A package with many siblings repeatedly fences the same directory. | Count directory syncs during a many-file install. Batch by distinct pinned parent directories, with bounded early flushes, before clearing intent. Preserve staged inode lifetime, synced ancestors, replay and WAL ordering. Verify both interruption boundaries in the existing recovery fixture. See `userspace/tools/tpkg/{package,transaction}.c`. |

## Keep the interfaces small

The account and storage protocols have different authorization and replay rules.
Both already share the copied-packet helper with close-on-exec FD receipt and
automatic disposal. The next useful extraction is their repeated monotonic
deadline/poll and checked peer-connection code. Keep each operation's allowed
FD count, retry policy and principal checks at the call site. The generic
`tunix_service_peer` attestation lives in `include/tunix/network_service.h`
even though storage and account code now consume it. Move that declaration to
a common service header and retain the old include for SDK source compatibility.
These changes do not require a central service dispatcher or another daemon.

The two login stages also each loop over the 1,024 possible descriptors issuing
individual closes. A batch close with explicit retained FDs could reuse VFS
descriptor retirement while preserving CLOEXEC, record-lock release and direct
binding withdrawal. Measure it separately from shell initialization. This
audit does not attribute the earlier multi-second shell delay to descriptor
cleanup.

## Validation and limits

On a Ryzen 9 9950X, the audit ran the host account record/database, user
database/store/auth, service policy/dispatch, storage layout/broker policy,
PTY status and network work-schedule targets. The BIOS AMD-Vi KVM
`test-user-service` fixture exercised authentication, rights and provider
replacement. `test-storage-tools` checked scoped disk operations, persistent
bytes and broker replacement on a disposable ext2 image.

The BIOS AMD-Vi `test-tpkg-tools` fixture
passed native POSIX locks and SQLite rollback/WAL checks, abrupt VM stop,
recovery with Linux SQLite and checkpoint verification after a Tunix reboot.
The live `test-userspace` suite also passed, including
stdio/fork, mount-namespace inheritance, 94 binding allocation/rollback cases,
and direct terminal fork/rights/foreground/CLONE_VM coverage.
Additional host targets `test-libc-memory`, `test-interval-timer`,
`test-network-direct` and `test-network-contracts` passed.

TLS sizes come from `nm -S -C` on `build/userspace/libc.so.1` and describe
ELF storage extent. The account snapshot size comes from a host C++20
`sizeof(service::users::Database)` probe. Queue counts, syscall counts and
locking costs above follow from code paths. Throughput, resident memory and
tail-latency effects need workload measurements. This review sampled
cross-subsystem paths. It did not requalify physical DMA isolation, review
every port or cryptographic primitive, or exercise the proposed failure cases.

## Follow-up measurements

On the same Ryzen 9950X, two-vCPU non-LTO KVM guest and disposable ext2 root,
three sequential trials compared revision `6bf9056` with the changes below.
Values are medians. The directory fixture enumerated all names, including dot
entries, in unindexed directories. It did not stat each file.

| Workload | Before | After |
| --- | ---: | ---: |
| Enumerate 64 / 256 / 1,024 files | 2.61 / 37.4 / 605 ms | 0.144 / 0.416 / 1.55 ms |
| Allocate 16 MiB with calloc and write the first and last bytes | 6.67 ms | 4.10 µs |
| Additional RSS for that sparse allocation | 16,388 KiB | 8 KiB |
| Read 16,384 lines (1 MiB) with getline | 2.16 ms | 0.727 ms |
| Immediate poll of 256 entries sharing an idle pipe | 71.7 µs | 36.8 µs |

Ordinary ext2 names can use backend inode identity under the descriptor's original
mount view. Sparse allocations retain demand-zero pages; writing every page still
incurs first-touch costs. Buffered line input searches spans, and immediate polls
omit wait registration. The poll fixture deliberately stresses repeated entries
for the same source; it does not measure network throughput.
