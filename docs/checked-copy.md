# Recoverable userspace copies

`tunix_copy_checked` lets libc copy a caller's buffer into or out of a shared service transport and report a short transfer if the buffer faults. Use ordinary `memcpy` when both ranges are known to be accessible.

## Copy contract {#contract-and-implementation-sequence}

The return value is the **number of bytes left uncopied**. The helper never sets `errno`. The wrapper can derive progress as `length - remaining` and apply its own short-I/O or `EFAULT` rules. Source and destination must not overlap.

| Condition | Observable result |
| --- | --- |
| Zero length | Returns zero without touching either pointer. |
| Overflow, non-user range, or missing auxiliary tag | Returns the full length before copying. This also lets libc run on an older kernel. |
| Resident, accessible data | Copies with GPR-only `REP MOVSB` in userspace. Returns zero on completion. |
| Demand or COW fault | The VM tries normal fault resolution first. A resolved fault resumes the copy. |
| Unresolvable user data fault at an audited copy instruction, including PKU denial | The kernel redirects execution within the leaf helper. It returns the residual count normally. A destination prefix can already have changed. |
| Fault in application code, on return, or during an unrelated signal handler | Ordinary fault delivery applies. CET, PKRU and machine-fault handling remain in force. |

The kernel installs one immutable RX helper page per executable address space. `TU_AT_CHECKED_COPY_V1` names the function directly. Fork preserves its address and shares resident code. Exec installs a fresh reservation. Public VM operations exclude replacement, writable aliases, unmapping and permission or key changes. Applications cannot nominate recovery instructions. See `include/tunix/checked_copy.h` for the public entry point.

A signal can interrupt the copy. Normal signal context restoration resumes it, even if the handler itself called the helper. The fixup needs no thread-local recovery flag and the call returns with its CET shadow stack balanced.

## IPC responsibilities

| Participant | Obligation |
| --- | --- |
| Writer | Reserve unpublished storage. Publish only a successfully copied chunk, with release ordering. |
| Reader | Hold the response credit during the copy. Acknowledge consumption according to the operation's contract. |
| Service | Validate lengths, indices, ownership and any shared headers against a private snapshot. A client's acknowledgement cannot prove what it read. |
| Wrapper | Check the connection identity and revocation state. A copy from retired pages can still succeed. Once a request is exposed, a lost acknowledgement leaves its outcome uncertain. |

The helper accesses only the caller's mappings. Concurrent writers can change the source, and recovery neither pins the buffer nor rolls back a partial copy. Large transfers can use a shared-buffer lease. See [direct terminal I/O](terminal-direct.md) for publication, consumption and fallback during revocation and shared-VM use.

## Validation {#status}

`make test-userspace` exercises dynamic exec, COW, fork, residual counts at both buffer boundaries, protected helper mappings, PKU write denial, ordinary fault delivery and concurrent `mprotect`/`munmap`. The nested signal test samples a live `REP MOVSB`, faults a second copy in the handler and checks the resumed outer bytes. The PKU test restores PKRU after verifying the denied store.

Run the required MWAITX, AUTO, masked fallback and UEFI service-launch checks sequentially. `build/checked-copy-*.log` records functional KVM coverage. Scalar or SIMD alternatives would need throughput measurements and their own instruction-level progress and fault tests.
