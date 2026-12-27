# Process address spaces and stack protection

## Entry, memory, and ownership

Each address space owns paired roots sharing its lower-half tables. The full
root borrows permanent supervisor branches; the restricted root maps only the
entry trampoline, IDT, per-CPU entry metadata, GDT/TSS, entry stacks and IST stacks. Dynamic
kernel PML4 branches are allocated before private roots exist and
are never pruned, so subsequent kernel mappings remain visible in every process.
VGA uses a supervisor high-half alias. User virtual addresses start at 64 KiB;
kernel addresses, holes, and permission violations are rejected by checked copies.

User reservations are now explicit half-open regions in an intrusive AVL index.
Subtree gap summaries let mmap skip fragmented ranges without walking their page
tables; unmap visits reserved extents and skips holes. Regions record permissions,
a backing-origin reference and byte offset. Partial unmap/protect reserve up to
two split nodes before mutation; OOM leaves the old region map intact. Compatible
slices coalesce after protection changes. Fork copies region metadata and retains
origins before copying COW leaves. A generation counts committed topology and
permission edits.

### Userspace stack policy

`getrlimit`/`setrlimit(RLIMIT_STACK)` expose a process-wide soft/hard byte limit.
The initial defaults are 8 MiB/unlimited. Limits are inherited by fork/clone and
retained by exec; raising the hard limit requires effective UID zero.
BusyBox ash exposes `ulimit -s` in KiB; use `ulimit -Ss 16384` to change only
the soft limit, and `ulimit -Hs` to inspect the hard limit. Lowering
a limit does not remove existing mappings or resident pages. Limits are not RAM
reservations, and allocation or address-space collisions can stop growth sooner.

The main stack starts with up to 64 KiB of zero-fill virtual mapping and grows
downward on data faults or kernel user-copy misses. Each growth checks the calling
process's current soft limit, prepares replacement zero-fill metadata, and moves
a reserved 1-MiB inaccessible gap below the new lower boundary. Growth is batched
up to 64 KiB where space and the limit permit. Only touched pages acquire physical
frames; existing resident/COW pages stay in place. Fork copies bounds and guard
metadata; shared-VM processes share the mapping but retain their own limits.
Growth admitted by one shared-VM process is subsequently mapped for its peers.

No growth crosses a neighboring mapping or makes the stack executable. Ordinary
mapping/protection operations cannot remove or make the reserved gap accessible.
Explicitly unmapping/replacing the bottom stack mapping disables automatic growth
there. Faults beyond the limit or into a blocked gap deliver SIGSEGV. Compiler
`-fstack-clash-protection` probes large native C/C++ frames so they cannot silently
jump over a guard into an unrelated mapping. Handwritten assembly and externally
built applications must obey equivalent probing rules.

Pthread stacks have explicit, fixed virtual extents, configurable with pthread
attributes, and demand-paged backing. See [pthread stack defaults](pthread-runtime.md#thread-runtime);
they do not use the main stack's automatic VMA growth. Each thread's CET shadow stack has its own guarded reservation and backing budget.
Handlers can use an alternate ordinary stack through [sigaltstack and SA_ONSTACK](process-lifecycle.md#signals-and-posix-scope). The native exec
argument budget and initial-stack fit are described in [disk exec](disk-exec.md). `test-userspace` exercises stack growth,
overflow, signal delivery, default/explicit pthread sizes and fork/exec limits;
bootstrap VM tests check lazy residency, independent fork growth and collisions.

### Generated code

A runtime can compile one or more functions into a private page batch using
`<tunix/jit.h>`. Keep mutable data in separate storage. Callers own the
synchronization that publishes entry pointers and tracks active readers.

| Phase | Runtime | VM guarantee |
| --- | --- | --- |
| Select | Use `tunix_jit_available()` to choose an engine. | Checks current policy without reserving authority. |
| Prepare | Call `tunix_jit_allocate(bytes)`. Finish emitting code and applying relocations. | Funds a private, page-rounded RW/NX extent. Fails the whole request if backing or a required memory lock is unavailable. |
| Seal | Call `tunix_jit_publish(base, bytes)` for the complete allocation. | Validates ownership and grant, retires writable translations on active CPUs, then grants RX and invalidates stale NX translations. |
| Execute | Release-publish entry points to readers only after success. | Ordinary calls use no kernel dispatch. CET remains active. Refaults restore the final permissions. |
| Replace | Publish a new batch. Stop new callers from reaching old entries. | A sealed page cannot be reopened or repatched with mprotect. |
| Retire | After the last call returns, use `munmap`. Also discard failed drafts this way. | No special code cache, permanent wiring or separate pool. |

Engines with relative branches can keep batches in range of one another.
[SpiderMonkey](firefox.md) uses this variant.

1. Reserve an inaccessible range with `tunix_jit_reserve`. The VM allocates
   address space without funding code pages.
2. Call `tunix_jit_commit` on a page-aligned, unused part. Failure preserves
   the reservation. Success creates a zero-filled draft. Seal it as above.
3. After quiescence, `tunix_jit_discard` retires a whole draft or sealed
   batch. The address range remains reserved through TLB retirement.
   No writable alias survives and partial batches are rejected.
4. Reuse adjacent free ranges together, or `munmap` the retired arena.

Ordinary applications may use this API. Signed services and drivers, set-ID
transitions and [profiled programs](capability-profiles.md#generating-executable-code)
start with restricted executable mappings. Only an explicitly granted profile
can publish generated code in a profiled image. The greeter launcher calls
`tunix_jit_disable()` before exec. This irreversible opt-out disables new
allocations, commitments and publication across exec and fork. Existing
code can still run and be retired.

Fork retains callable sealed pages. An unfinished draft becomes private,
non-publishable data in the child. Multiple processes sharing one VM cannot
create drafts, and a live draft prevents new process owners. Threads within
one process can compile concurrently. For shortage or refusal, keep executing
the interpreter or previously compiled functions.

### Demand paging and concurrency

Anonymous mmap reserves zero-fill regions without allocating data pages. Immutable
ELF segments populate file bytes and zero-fill partial pages and BSS on
demand. Whole writable BSS spans use the [anonymous folio policy](vm-pages.md#transparent-anonymous-memory).
The final partial file page always preserves its source prefix.
Backing metadata is shared across fork/splits; resident frames belong to
reference-counted PTEs with stable owned-page identities and explicit aliases.
Fork shares resident pages COW; untouched pages remain absent. See
[owned pages and residency](vm-pages.md) for fault preparation, compressed paging
and wait pins.

| Backing or fault | VM behavior |
| --- | --- |
| Ordinary private or POSIX/System V shared page | Eligible for pressure compression. Disk swap is unimplemented. |
| CET or service/driver transport page | Remains wired. |
| Regular ext4, ext2 or FAT32 mapping | Uses a reclaimable canonical file page. A `MAP_PRIVATE` write creates anonymous COW backing. |
| Anonymous allocation still fails after bounded reclaim | Report OOM and deliver `SIGKILL`. |
| File EOF or file I/O fault | Deliver `SIGBUS`. |
| Guard or permission fault | Deliver `SIGSEGV`. |

See [file mapping contracts](vm-cache.md) for cache ownership and invalidation.

A writer-preferring sleeping topology lock protects region/ancestor lifetimes.
Uncontended readers use per-CPU counters; their lease tokens retain the original
counter across migration. Writers close admission before draining every counter.

Faults and checked copies hold shared leases, then one of 32 page-address-striped
sleeping mutexes. Independent page domains can populate, COW and copy concurrently;
same-page operations serialize through shootdown and alias access. Ancestor
publication uses compare/exchange; losers release their private prepared table.
Mapping edits, fork and permission changes require an exclusive topology lease.

Immutable-source misses now pin the backing, prepare bytes without VM locks,
and revalidate the address-space generation, backing identity and logical offset
before installing a PTE. Discarded preparations release frames and backing pins
outside topology locks. The CPL3 checked-copy helper uses this same source path.

Checked copies preflight source misses outside topology, then retain topology
through the actual complete copy so fork cannot write-protect its frame mid-copy.
No copy retains an alias after its page lock. Regular-file faults use this preparation path with filesystem ownership
exclusion; shared write faults additionally admit dirty state before publication.
A valid buffer can still receive a partial copy if later page population runs out
of memory.

Futex admission populates before taking queue locks; wait predicates
remain IRQ-masked, nonfaulting reads. Empty ancestors persist until space exit.

Unmap/protect seek resident leaves, so a terabyte of untouched reservation costs
a bounded page-table walk. Metadata splits are prepared before mutation; partial
unmap can return ENOMEM without changing topology. Remaining scalability work
includes preparing topology mutations outside the exclusive lease, shortening copy leases and reclaiming empty page tables.

#### Syscall entry and return

SYSCALL uses RAX for the operation and RDI/RSI/RDX/R10/R8/R9 for arguments.
RCX/R11 are clobbered. Tunix defines its own ABI in `include/tunix/abi.h`; familiar
Linux numbers/registers do not imply Linux binary compatibility. Kernel errors
are negative errno; libc returns -1 and sets errno in the calling thread's TLS.
Bootstrap TLS contains a self pointer at offset 0 and errno at offset 8.

KPTI is always enabled. Entry saves state on a mapped per-CPU stack, loads the
full root, clears AC, and transfers ordinary user frames to the current thread
stack before C++. Return copies the frame back before loading the restricted
root. SMEP and SMAP are required and enabled on every CPU; kernel user copies use
supervisor direct aliases and require no STAC window. Interrupt entry establishes
CPU-local GS; paranoid IST entry uses the kernel-programmed RDTSCP CPU index and
compares the actual GS base with the expected CPU pointer. User GS may be any
canonical value, including a negative address. A software IST probe exercises
the kernel-CS/user-GS transition window. Real NMI/MCE and kernel faults remain
fatal; user exceptions on ordinary stacks become process signals.

Returns initially use IRETQ. Signal contexts cannot import privileged selectors,
IOPL, NT, or VM flags. User RIP must be executable; ordinary user pages obey W^X.

#### File mappings and ELF image admission

Anonymous and regular ext4, ext2 or FAT32 `mmap`, `munmap`, and `mprotect`, including
PROT_NONE, are supported. File mappings also support `msync`; see
[permission and synchronization limits](vm-cache.md).

#### Exact placement and resizing

| Operation | Contract |
| --- | --- |
| `MAP_FIXED_NOREPLACE` | Reserve a page-aligned address atomically. A collision returns `EEXIST`. |
| `MAP_FIXED` | Replace ordinary user mappings only. Active lock publication, SysV attachments, images, CET stacks, JIT, device, helper and service regions stay protected. Destructive replacement under `MCL_FUTURE` returns `EAGAIN`. |
| `MAP_NORESERVE`, `MAP_POPULATE` | Ordinary reservations already charge pages on demand. Population requests a best-effort read or write prefault. |
| `mremap` | Resize a nonempty range within a single ordinary mapping. `MREMAP_MAYMOVE` allows relocation. `MREMAP_FIXED` also requires MAYMOVE and a disjoint destination. Locked growth and conflicting page isolation return `EAGAIN`. |
| `mincore` | One byte per page. Sample local residency and shared-memory slots. Shared file descriptions with write authority can also sample canonical cache pages. Other file mappings may report zero until faulted. A sample holds no pin. |

A live futex subscription pins the identity of its address. Replacement,
relocation and shrinking away a pinned page return `EBUSY`. A pin elsewhere
does not prevent growth in place or a shrink that keeps its page.

Relocation prepares only the occupied part of a sparse reservation. It moves
reverse mappings and compressed locators without copying data. The VM stages
translations until all old TLB entries retire, preserving COW, protection
keys and the page's original permissions. Moving one shared mapping leaves
the object's other aliases in place. Later truncate and pageout operations
find the moved pages at their new addresses. The allocator can use this same
path for [large allocations](libc-runtime.md).

`test-userspace` moves an advised memory-file alias before fork, then checks
writes, shrink, regrowth and pageout through both mappings. `benchmark-vm`
moves a private ext4 mapping containing both a COW page and borrowed cache
pages before truncating the file.

### Executable layout and ASLR

Exec validates ELF geometry, segment permissions and entry. It allocates a
new address space and draws the layout from [Fortuna](random.md) before
publishing it. Fork keeps existing addresses and cursor state. A mapping hint
can select a valid gap without changing future automatic placement.

| Mapping | Placement |
| --- | --- |
| Main program | ET_DYN/PIE gets a randomized load bias. ET_EXEC retains its linked addresses. |
| Interpreter and libraries | A separate interpreter bias and a fresh start per DSO. Searches honor PT_LOAD alignment and fall back to the whole user range. |
| Heap | mallocng metadata, groups and large allocations use a dedicated anonymous mapping cursor. Allocating from an existing group needs no extra syscall or entropy draw. |
| Ordinary mappings | Independent first-fit cursor. Large anonymous ranges prefer 2 MiB alignment. |
| Stack and TLS | Randomized main stack ceiling. Thread stacks, CET shadow stacks and TLS use independent cursors. Guards and stack limits still apply. |
| JIT and kernel helpers | Separate code-draft and read-only helper placement. Publication and write/execute policy are unchanged. |

Each general starting window has 31 variable page bits before alignment.
The main stack has 28. Alignment, occupied gaps and request size can reduce
the possible positions. Windows are placement preferences, so a reservation
can span them. When a range retires, only its own automatic cursor reuses
the hole. This keeps thread churn from creating an unbounded trail of
empty ancestor tables.

The region tree tracks two free-space measurements per subtree. The raw
gap serves base pages. The second measures usable bytes after rounding
the start up to a 2 MiB boundary. This lets a large request skip a whole
collection of otherwise promising holes. Other ELF alignments use the
raw gap as an upper bound and check alignment during the same walk.

`USER_ASLR=0` makes layout starts deterministic for debugging. The standard
build requires an admitted seed before user startup. `test-userspace`
compares independent execs over a private pipe without printing addresses.

Stacks supply argc, argv, envp, AT_PAGESZ, AT_ENTRY, AT_PHDR, AT_PHENT, AT_PHNUM
and AT_BASE. The native auxiliary vector also supplies the exec-time managed
page count for `sysconf(_SC_PHYS_PAGES)`, including in capability mode.
Static TLS uses x86 variant II before FS:0; the bootstrap TCB preserves
self/errno at offsets 0/8.

Ordinary dynamic launches supply a resolved `AT_EXECFN` when the executable has
a reachable pathname. The [native loader](runtime-loader.md) admits the startup
dependency graph and validates SysV and GNU symbol tables, symbol versions,
RELA and packed RELR. It completes ordinary relocations before IFUNC resolution,
enforces W^X and RELRO, installs TLS and invokes dependency constructors.

Executable segments and file-backed library pages share the kernel's demand-backed
image API. Loader snapshots pin a mapped image across callbacks. Runtime unloading
also requires application quiescence for raw function pointers.

See [exec argument accounting](disk-exec.md#argument-and-interpreter-scripts)
for the stack-derived argument and environment allowance.

#### Fork and translation invalidation

Fork shares reference-counted data frames and marks writable leaves COW in both
roots. The child is published only after the parent's writable translations drain.
A write fault copies shared storage; an exclusively owned COW page simply regains
write permission. OOM during preparation rolls back references/tables. Checked
kernel writes resolve COW as well. Unmapping retires up to 32 frames per acknowledged
invalidation batch. Empty user page-table ancestors stay allocated until space exit.

Each space tracks CPUs that may use its root. Entry publishes membership before
the flushing CR3 load; leaving clears membership after loading the kernel root.
A CPU entering after a shootdown's mask snapshot cannot reuse old translations.
User invalidations target that mask; shared kernel changes still broadcast to all
online CPUs. Without PCID, both entry/exit CR3 loads flush.

With PCID, each CPU
recycles tag 0 for full roots and tag 1 for its current restricted root. Scheduler
admission invalidates tag 1 before reuse; entry/exit can then use no-flush loads.
Both tags are invalidated on shootdown. INVPCID is required and also serves
context-0 flushes when PCID is absent. Multiple cached process
pairs and generation-based retention across scheduling remain future optimization.

Ordinary kernel and IRQ code stays GPR-only. Switches eagerly preserve full
enabled extended state and TLS, including AVX-512 when available. Exec restores
the initial FP environment. The FXSAVE diagnostic build also disables compiler
AVX in userspace and tests the available SSE state instead.

## Shadow stacks and PKRU

Every native executable, interpreter and DSO must advertise the GNU SHSTK property.
The bundled toolchain uses `-fcf-protection=return` and marks the audited assembly
with the linker's `-z shstk` contract. Both loaders reject missing, malformed or
incompatible properties. IBT is not required and there is no CET-disable API.
`shadow_stack_status(uint64_t*)` reports `TU_SHSTK_ENABLED` through
`TU_ARCH_PRCTL/TU_ARCH_SHSTK_STATUS`; hardware CPUID exposes PKU availability.

Each user thread reserves 8 MiB for its shadow stack, with inaccessible pages at
both ends. The top 4 KiB is resident at admission. A hardware CALL or kernel
signal push at the resident frontier admits one more 4-KiB sealed page. Both
the process and the original real UID pay for growth under their task-byte
limits, and the global task-backing budget applies. Exceeding a limit faults
the thread.

Fork copies the calling thread's resident chain and charges the
child for it. Threads absent from the child leave no shadow reservation there.
Clone with a new ordinary stack and exec start with fresh shadow chains. Kernel ownership
blocks ordinary mmap/protect/unmap/copyout from altering shadow regions.

SSPs are preserved
explicitly on scheduling, independently of SIMD. CET policy
is immutable per CPU. Return validates the live task-owned reservation bounds
without a VM lock; only exec/retirement can replace/release that reservation.
Retirement releases mappings after the thread has left its stack and root.

Signals save SSP and extended state in kernel-owned nesting records. Delivery
pushes the handler restorer through a checked WRUSS helper, using a topology/page
lease and IRQ exclusion to pin the active root. A normal handler RET consumes that
entry; sigreturn verifies the expected SSP and restores the saved PKRU. Handlers
start with PKRU=0, as do exec and initial tasks. Fork/clone inherit current PKRU;
nested handlers restore their interrupted handler's rights. PKRU writes made by
the handler do not escape signal return. CET failures report SIGSEGV with
TU_SEGV_CPERR; protection-key faults report TU_SEGV_PKERR. Kernel CET faults are fatal.

All public mappings currently use key 0. Key allocation/assignment, public shadow
stack allocation for coroutines, and general language exception unwinding remain outside this interface. See [CET-aware nonlocal jumps](libc-runtime.md#cet-aware-nonlocal-jumps).
Future APIs must coordinate
ordinary stack, SSP, PKRU and signal restoration. PKU is data-access control, not
instruction-fetch protection or an IPC authorization mechanism. Checked kernel
copies use supervisor aliases and currently bypass PKRU while enforcing VM
permissions; driver/service isolation continues to use process boundaries.

`make test-cet` runs userspace CET/PKRU tests and intentional kernel return,
shadow-store, direct-alias-store and shadow-guard violations. `test-xstate` checks
userspace PKRU preservation under all save backends. Success on a CPU without
PCID does not validate active PCID.

## VM qualification and remaining work

The scheduler reuses one PCID pair on each CPU. Inactive processes lose
their cached translations at the next admission. The Intel N100 has
exercised this path. Retaining several PCID pairs per CPU and shortening
VM topology leases are possible optimizations.

Host ASan/UBSan tests now also exercise the production interpreter's malformed
metadata, relocation bounds, unsupported formats, weak symbols and TLS offsets.
Boot checks cover sparse demand reservations, restricted-root exclusions,
SMEP/SMAP and ELF rejection. Userspace races first-touch/COW faults and repeatedly
executes a dynamic PIE with shared-library TLS and constructors/finalizers.
Keytest independently exercises static PIE and compiler TLS.

Host tests exercise the production region index against an independent interval
oracle, including adversarial insertion/deletion, overflow and augmented gap
search work. In the alignment fixture, 16,384 small mappings each overlap
two neighboring 2 MiB spans. A full-range query has to reject the tree at
the root. Removing a mapping must uncover the first usable aligned hole.
Boot failpoints cover metadata/split/fork rollback, coalescing and
sparse unmap across a 1-TiB hole. The userspace suite requires concurrent region
split/coalesce coverage. The opt-in benchmark reports fragmented-region search
TSC ticks and visited nodes separately from functional tests. It also reports
concurrent 256-byte copyout/copyin costs for one shared space, with one worker
per CPU. These samples measure the current implementation; they do not establish
a speedup over the old lock or hardware performance from TCG.
