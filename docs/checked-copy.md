# Recoverable userspace copies

Approved design, 2026-10-29. This is a general kernel/libc facility for transparent
service-backed interfaces, not a replacement for ordinary memcpy and not an IPC
authority mechanism. Ordinary memcpy keeps its existing contract and implementation.

## Contract and implementation sequence

1. Supply one immutable RX helper page in each executable address space, discovered
   through a Tunix auxiliary-vector tag. Fork retains its location; exec gets a
   fresh mapping. Deny unmap, replacement, protection/key changes and writable
   aliases through public VM operations. The helper uses normal calls/returns and
   preserves CET shadow-stack balance. Applications cannot register recovery PCs.
2. Provide a leaf copy function returning the number of bytes NOT copied. Zero
   means success; zero-length copies do not access either pointer. Nonzero results
   may follow modification of a destination prefix. Overlap is unsupported. Reject
   non-user ranges/overflow before copying. Do not claim snapshot or rollback.
3. Resolve demand paging and COW normally first. Recover only user data-access
   page faults at exact audited helper instructions, including denied PKU access.
   Never bypass PKRU, catch CET violations, mask machine faults, or intercept
   application instructions or return-address faults. A recovery redirect remains
   within the leaf function and returns normally. No process-global signal handler,
   per-call registration, or mutable thread-local recovery flag is needed.
4. Start with GPR-only REP MOVSB and explicit residual accounting. Measure scalar
   small-copy and capability-selected ERMS/FSRM variants before tuning. Optional
   SIMD variants require their own exact fixup/progress validation. There is no
   syscall on the resident successful path; paging still enters the kernel.
5. Qualify source/destination boundary faults, demand-zero/COW, partial progress,
   protected helper mappings, ordinary fault delivery, signals/nesting, PKU, CET,
   fork/exec, threads and concurrent mapping changes before terminal integration.
6. Integrate shared terminal transport with libc dispatch and coordinated process,
   descriptor and foreground revocation. Keep the same userspace service behind
   mediated fallback. Cross-process CLONE_VM retains that fallback policy.

## IPC responsibilities

Writers reserve unpublished storage, copy, then release-publish a completed chunk.
A failed copy must not expose an incomplete request. Readers retain response credit
through copying and acknowledge according to the operation's consumption policy.
Wrappers decide EFAULT versus a short transfer; the primitive reports progress and
never sets errno. A disconnect after exposure can have an uncertain outcome and
must not trigger automatic replay. Direct clients can lie about copying: client
ACKs do not authenticate access or establish that data was never observed.

Recovery does not pin buffers, prevent concurrent mutation, or validate a message.
Trusted service state uses validated local snapshots of untrusted shared headers;
lengths, indices and ownership still need checks. Large messages may transfer
shared-buffer leases instead of copying. Successful copies from inert retired
terminal pages do not prove live authority: protocol sequencing and revocation
remain necessary. Keep the kernel authority gate and immutable connection identity.

The helper is freely callable within a process's existing address space; it grants
no cross-process access. Only its recognized data instructions suppress fault
signals. Interrupted copies resume through normal signal context restoration;
faults inside unrelated signal handlers keep normal behavior. Async signal safety
of the complete IPC wrapper is a separate property from this leaf primitive.

## Status

The v1 helper and libc entry are implemented. `include/tunix/checked_copy.h`
defines `TU_AT_CHECKED_COPY_V1` and `tunix_copy_checked`. The private auxiliary tag
names the function directly, not an ELF vDSO header. The kernel stores the helper
address in Space; only trusted VM code supplies it. Fork shares immutable code
backing when resident and preserves the address. Exec installs a new reservation.
Normal mmap searches exclude it, and mprotect/munmap reject it. No key-changing
public API is currently exposed; future VM APIs must retain this restriction.

The initial implementation intentionally uses one GPR-only REP MOVSB variant,
without claiming optimal throughput. Noncanonical ranges and overflow are rejected
before access. If an older kernel omits the auxiliary tag, libc reports all bytes
uncopied; it never silently substitutes an unsafe memcpy. Zero-byte calls succeed.
The source, destination and return stack are in the caller's address space. A
faulting return stack is outside the recovery contract and retains normal fault
handling. PKU tests deny key-0 writes after preparing the call/return frames,
verify no protected destination store, then restore PKRU before ordinary execution.

`make test-userspace` runs the native copy suite, including dynamic exec, COW,
source/destination boundary residuals, helper protection, PKU write denial,
ordinary fault delivery and concurrent mprotect/munmap. Its signal stress requires
observing a live REP MOVSB instruction in the interrupted context, executes a
faulting copy in the signal handler, and verifies the resumed outer bytes. Run
required MWAITX, AUTO, masked fallback and UEFI service-launch checks sequentially.
Evidence is retained as `build/checked-copy-*.log`; these are functional KVM tests,
not throughput or bare-metal qualification.

Transparent terminal dispatch now uses this facility. See terminal-direct.md for
its separate publication, authority, read-transaction and lifetime contracts.
