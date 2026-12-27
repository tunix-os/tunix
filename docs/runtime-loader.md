# Native runtime loading

`<dlfcn.h>` provides `dlopen`, `dlsym`, `dlclose` and thread-local, consuming
`dlerror`. This native source-port interface requires a program started by
`/lib/ld-tunix.so`. Static programs, including BusyBox, cannot acquire a
second libc through a plugin. [Confined Linux workers](linux-abi.md) use
a separate Linux glibc runtime in their own process.

The [native SDK](ports.md) links ordinary dynamic programs and libraries to one
`/lib/libc.so.1`, with a shared allocator, thread registry, errno and loader state.
Libc is a startup dependency and uses initial-exec TLS for its own fast paths;
runtime plugins retain global-dynamic TLS. Existing bundled dynamic fixtures
still supply libc from their executable and must not link a second runtime.

Build a native dynamic PIE with exported application symbols, SysV or GNU hash tables, eager
relocations and GNU SHSTK properties, as in the `child.elf` rule in
`mk/userspace.mk`. Build plugins with `-fPIC` and the same native ABI. Legacy
fixtures export libc from the executable; SDK applications use shared libc.
Plugins must not bundle an independent libc runtime.

### Inspecting a loaded image

The `dl_iterate_phdr` callback can inspect `PT_DYNAMIC` with the types in
`<link.h>` and `<elf.h>`. Tunix leaves address entries in the dynamic
table in link-time form. Add `dlpi_addr` once to `p_vaddr` and to each
`d_ptr`. Sizes, flags and symbol indices need no adjustment. Copy information
you need to keep, or retain a library handle beyond the callback.

## Lookup and admission

| Call or flag | Lookup and visibility |
| --- | --- |
| `RTLD_NOW` or `RTLD_LAZY` | Specify one. Tunix binds eagerly for both so it can finish RELRO before constructors. |
| `RTLD_NOLOAD` | Acquire an existing object or fail without opening a file. |
| `RTLD_NODELETE`, `DF_1_NODELETE` | Retain the object and its dependencies through process exit. Reopening preserves initialized state. |
| `RTLD_LOCAL` | Default visibility. The object does not gain global visibility from this flag. |
| `RTLD_GLOBAL` | Publish the object and its declared dependency closure. |
| `dlopen(NULL, RTLD_NOW)` | Return a handle for the main/global scope. |
| `dlsym(RTLD_DEFAULT, name)` | Search the global scope in load order, even when registry slots have been reused. |
| `dlsym(handle, name)` for an ordinary object | Search the object first, then its declared dependencies breadth-first. |
| `dlsym(RTLD_NEXT, name)` | Start after the calling image in load order. Include its declared local dependencies when the caller is local. |
| `dlvsym(handle, name, version)` | Match the exact version, including hidden non-default versions. Ordinary lookup uses the default definition. |
| `dladdr(address, info)` | Identify the image, plus a matching exported dynamic symbol when available. |
| `dlinfo(handle, request, out)` | Query the base namespace, public link map, program headers, TLS module ID or current thread's existing TLS block. |
| `dl_iterate_phdr(callback, data)` | Visit a pinned snapshot in load order. Stop on a nonzero callback result. |

Include `<link.h>` for program-header traversal. The loader releases its gate before
a callback. Closing a handle during traversal cannot unmap the snapshot.
A concurrent fork from a different thread can return `EAGAIN` during traversal.
Names, link maps and program headers are borrowed. Keep a live handle when
using them after a lookup or callback.

Relocation provider pins preserve lifetime without adding names to ordinary
handle lookup. An exported pointer holds no lifetime reference of its own.
This lookup contract covers a subset of ELF interposition.

### Dependency search

1. Match a loaded dependency by name. An explicit absolute `dlopen` uses its selected path.
   When a caller publishes an absolute-path DSO with `RTLD_GLOBAL`, the
   object's `DT_SONAME` can also satisfy a later basename request in that
   process. Local objects keep their private path. Unloading retires the alias.
2. For a direct `DT_NEEDED` basename, try the requester's `DT_RUNPATH` in order.
   Entries accept `$ORIGIN` or descendants such as `${ORIGIN}/support`.
   A program in `bin` or `sbin` may also specify `$ORIGIN/../lib/<package>`
   and descendants. The loader consumes that prefix before lookup. Empty
   entries, other dot traversal and other substitutions are invalid.
3. Try `/lib` and then `/usr/lib`. Only `ENOENT` permits fallback.

Ordinary dynamic exec publishes the resolved VFS path in `AT_EXECFN`.
Scripts use the final interpreter. An anonymous descriptor launch cannot
invent an origin from the argument vector. Dependencies use their own
selected directories. The search is non-transitive. Secure execution
and [capability profiles](capability-profiles.md) reject private paths.
The loader never searches environment variables.

For example, link `/usr/bin/example` with `-Wl,-rpath,'$ORIGIN/../lib/example'`
in a shell. Install its private DSOs under `/usr/lib/example` in the same
package. For a Make recipe double the dollar sign. [tpkg](tpkg.md)
follows the package's own links and accounts for the external dependencies
of those libraries without exposing their SONAMEs to unrelated packages.

Image sources use
`O_TUNIX_IMAGE_SOURCE`, preserving filesystem permission checks and a stable
inode lease. The older `O_TUNIX_IMAGE` copied-snapshot interface remains available.

On secure exec, the source walk verifies root ownership and excludes group-class
and other writes on each directory and the target file. A final root-owned
symlink may name a sibling, for example `libtinfo.so.6 -> libtinfo.so.6.6`.
Each hop repeats the checks. Absolute targets, directory components, `.`,
`..`, user-backed mounts and intermediate symlinks are refused. This exception
applies only to `O_TUNIX_IMAGE_SOURCE` with link following enabled. Interpreter
and capability-profile path checks stay symlink-free.

The libc loader refuses runtime loads for active authenticated service roles.
The kernel also denies these images executable anonymous, file and shared
mappings through ordinary mmap or mprotect and denies the [JIT API](process-address-space.md#generated-code).
Privileged operations still require independent checks of the caller's grants.

Confined callers cannot
open new pathname sources; loading does not create filesystem authority. The
existing secure-exec search and credential rules also apply to runtime loads.
Cross-process `CLONE_VM` peers cannot operate another process's loader registry.

### Interpreter search and symbol publication

The interpreter and libc share one checked symbol index. Each import computes
its hash pair once. GNU bloom filters can reject a library before reading its
symbol table. Existing SysV images use bounded chains. Version identifiers
belong to their image, so binding compares the referenced names across images.

Packed `DT_RELR` runs adjust writable words once, before ordinary RELA processing.
Relocations and resolvers run in separate passes. Text becomes executable before
IFUNC callbacks and RELRO is sealed before constructors.

The interpreter publishes a read-only startup graph through native auxv tag
`0x54550003`, separate from startup TLS and checked-copy tags. Startup objects
remain permanent. Runtime staging reuses checked ELF metadata, relocation and
protection helpers. Preparation/syscall failures return errors and release
provisional mappings.

Demand I/O faults follow the VM signal policy, including
SIGBUS on unavailable image backing; they cannot always be converted to dlerror. Constructors execute only after the whole new graph
has relocated, passed callback checks and received final W^X/RELRO permissions.
RELRO may include final-page padding and span alignment gaps between readable
load segments. Sealing changes only the covered mapped pages.

The interpreter grows its startup graph from discovered dependencies and walks
constructor order on a mapped work stack. Small graphs and TLS layouts use the
legacy handoff for installed programs. Larger graphs and TLS layouts publish
size-checked v2 records.

The runtime registry allocates stable module records
and sparse dependency edges as it discovers objects. It reuses empty slots
under fresh identities and releases the live handle index when empty.
Library names may span 255 bytes and explicit absolute plugin paths 4095 bytes.
Names exceeding the handoff's inline storage share the read-only program-header mapping.

Source file length and virtual image extent are
independent of resident memory. Program-header storage follows the validated
table size up to [Linux's 64 KiB executable-loader limit](https://github.com/torvalds/linux/blob/v6.12/fs/binfmt_elf.c).
`PT_INTERP` storage follows its validated length up to `PATH_MAX` including NUL.
Each mapped ELF table must fit its readable load segment.

The dynamic table
must contain a `DT_NULL` entry within its file-backed extent. Startup callback
arrays use their declared size, with each target checked against executable
segments. TLS storage follows the checked segments, zero-fill sizes and
declared power-of-two alignment.

Module
and handle identities never wrap or reuse; exhaustion returns an error. Runtime
TLS caches only modules the current thread touches. Cache hits check the shared
unload generation, and the next lookup after an unload reclaims stale blocks.

### Limits

The loader has one namespace. It rejects GNU-unique symbol bindings, REL,
text relocations, preinit arrays, transitive RPATH and cyclic dependency
initialization. New runtime modules use global-dynamic TLS. Startup TLS
offsets stay fixed.

## Demand-paged images

Startup dependencies and `dlopen` share one image-mapping path. A private,
read-only `mmap` of an admitted source supplies ELF headers/notes without reading
the whole file. `TU_IMAGE_MAP(fd, 0, 0, 0, 0, 0)` independently validates ELF64
ET_DYN geometry and SHSTK properties, prepares every segment and gap, then
publishes the complete randomized VA reservation under one topology writer.
Load bias satisfies the largest validated `PT_LOAD` alignment.

A segment's
virtual address and file offset must agree modulo its declared alignment.
It returns the load bias directly, with no fallible copyout after publication.
Only image descriptors with READ and MAP_READ rights qualify. Metadata views
cannot be upgraded beyond read-only; ordinary mutable-file mappings still cannot
supply executable pages. No general `MAP_FIXED` operation is required.

Clean complete ext4 and ext2 pages use the existing canonical inode/page cache, shared
across independent processes and load addresses. Permanent embedded images have
bounded boot-long source identities in the same reclaimable clean cache. Private
writable segments initially share clean frames read-only; relocations and data
writes take COW faults. Partial first/last segment pages are privately initialized
from the precise file interval, with zero prefix/tail padding. BSS pages allocate
zeroed storage only when touched. A full page that later becomes writable through
`mprotect` still requires COW; cache pins prevent in-place modification even if
only one process currently maps that page.

Source I/O failures never install zero-filled substitutes: unavailable image
backing raises SIGBUS on a userspace fault (checked kernel copies return failure).
The inode lease excludes content/authorization mutation while a mapped image is
in use (`ETXTBSY`). Closing its source FD does not release mapped backing. Region
splits, fork and namespace detach retain the exact source incarnation; final
unmap/exec/exit queues lease retirement outside VM locks.

New opens are always
reauthorized. Concurrent leased opens of the same inode/UID/attachment/nosuid
policy share one charged source. Attachment identity keeps independent namespace views from
retaining each other solely through accounting reuse; their canonical physical
pages still share. Copied snapshots retain distinct charges. Source-object and
logical-byte quotas from [disk execution](disk-exec.md) remain enforced.

Read-only sysctls `vm.image_maps`, `vm.image_shared_faults`,
`vm.image_private_faults` and `vm.image_cow_faults` count successful library
reservations, cache-backed image PTE installations, private image PTE fills and
private image COW copies. They are cumulative diagnostic totals, not per-process
RSS, unique physical-page counts or hardware fault counts: checked kernel copies
can populate pages too. File-backed executable residency shares the ordinary
cache budget and participates in the mapped-cache reclaim described below.

## Reclaim and refault

Clean canonical image pages can leave RAM while their virtual mappings remain.
The common cache reverse-map registry covers ordinary file mappings, executable
images, interpreters and metadata views. Each cache incarnation indexes its
address spaces, with one counted membership per space and a local region list.
Splits/coalescing reuse that membership; fork registers its new space. Up to
65536 region memberships per cache object are admitted, including reservations.
Reclaim walks batches of 32 retained spaces without allocating a process-sized
snapshot. File offsets select the affected virtual subranges, so a scalar cache
candidate does not scan every resident page in a large executable.

Revocation closes new-space admission and increments the cache publication epoch.
It then takes each space's topology writer, removes reconstructible PTEs and
completes SMP TLB shootdowns before dropping frame pins. A nonpresent marker owns
no frame and records subsequent image refaults; fork preserves markers and unmap
clears them before VA reuse.

An image fault prepares backing outside VM locks and
must revalidate both the virtual mapping and cache epoch before publishing.
Prepared loans or active kernel consumers can postpone physical eviction; they
never permit stale backing to be reused. The ordinary filesystem domain protects
canonical inode retirement; immutable embedded-cache owners hold revocation
admission through cache invalidation.

Aged reclaim samples hardware PTE accessed bits and kernel-copy accesses. Any
recently accessed image alias gives the canonical page another pass, with a
shootdown after clearing accessed bits so later CPU accesses are observable.
Strong demand pressure can bypass aging after bounded attempts. Modified private
COW pages, private segment boundaries and allocated BSS remain resident under the
existing anonymous-memory policy; swap is not implemented. Image leases remain
held even when all clean PTEs are absent, preserving exact bytes, authorization
and source/mount lifetime for refaults. A lost source still produces SIGBUS.

Futex keys on cached pages temporarily retain the frame, backing and source.
Opportunistic reclaim leaves those PTEs resident until unsubscription completes.
These pins do not grant write authority. Explicit unmap can remove the VA while
retaining the key's backing until retirement; a mandatory file retirement can
refuse outstanding cache loans. DMA, MMIO, shared-memory and service mappings
keep their existing ownership protocols.

`vm.image_reclaim` enables this policy; `vm.image_reclaim_age` selects accessed-bit
second chances for aged requests. Read-only counters report reclaimed PTEs,
refaults, second chances, scan observations and stale prepared-fault retries.
`vm.reclaim_pages` requests one bounded synchronous cache sweep for diagnostics;
it is not a recurring background setting or a promise to free that many pages.
See [runtime controls](runtime-tuning.md).

## Indirect functions

Static PIE startup, the interpreter, `dlopen` and `dlsym` support
`STT_GNU_IFUNC` and x86-64 `R_X86_64_IRELATIVE`. Ordinary relocations finish
across the graph first; segment permissions become RX/RW before resolver calls,
and RELRO becomes read-only afterward. The kernel validates static relocation
records but never executes resolvers. Static libc startup performs those calls
before thread initialization and refreshes the TLS initializer snapshot afterward.
Init now uses this same static-PIE path. The interpreter retains independent
bootstrap memory routines, with no dependency on unresolved libc IFUNCs.

A resolver has the native x86 signature `implementation_pointer resolver(void)`.
It must be deterministic/idempotent and must not allocate, perform I/O, access
TLS, assume constructors have run, create threads, call unresolved IFUNCs, or
reenter the loader. Runtime loader recursion is explicitly refused. Resolvers
can run repeatedly; there is no per-symbol result cache. Malformed resolver
addresses and results outside executable image segments are rejected, including
NULL results. Runtime calls occur under the loader gate; a resolver must not
block waiting for another thread to enter the loader.

Selected runtime implementation owners become dependency pins, separate from
symbol lookup visibility. `dlsym` retains the selected owner through its source
handle's module, or the defining module for default-scope lookup. Default lookup
does not permanently pin a runtime library through the main executable. The caller must still keep the handle and quiesce exported
pointers before `dlclose`. Startup graph owners are permanent. This prevents
reclamation through the loader; it does not sandbox a resolver's arbitrary code.

Native auxv `TU_AT_CPU_FEATURES_V1` publishes the intersection of online CPUs'
usable AVX2, AVX-512 F/BW/VL, ERMS and FSRM capabilities. Vector bits also require
the enabled xstate layout. CPU hotplug is not supported; future admission must
preserve this published contract. Startup initializes reserved
`__tunix_cpu_features` before IFUNC calls; plugins use the application's exported
word from the process's libc runtime, not an independent libc. It is a selection
input, never an authority grant.
`TU_AT_STATIC_IFUNC_V1` is a private libc/kernel handoff encoding main bias plus
one when static resolution is pending. [Libc primitives](libc-primitives.md)
describes the resulting selection policy.

## Lifetime and synchronization

The futex-backed registry gate covers staging, publication and bookkeeping. It
never covers application constructors, finalizers or TLS destructors. Same-thread
recursive constructors may reopen their initializing module; unrelated opens of
that module wait for publication. A dependency undergoing another transaction can
return a retryable load failure. A finalizer cannot reopen its own retiring module.
Other unrelated loader operations remain possible during callbacks.

On unload, libc drains plain `atexit` callbacks whose executable addresses belong
to the retiring image before running its ELF finalizers. Any callbacks added by
those finalizers are drained before the cohort is unmapped. Ordinary process-exit
callbacks and C++ DSO destructors retain their existing registration semantics.

Before final `dlclose`, the application must quiesce all calls into the library,
remove callbacks and stop using its exported code/data/TLS pointers. The loader
cannot discover arbitrary application pointers or active instruction streams.
Handles, dependencies, relocation providers and registered TLS destructors retain
objects. Each thread allocates destructor records as they are registered and
releases them in reverse order.

Final close finds the unreachable group, runs finalizers in reverse
initialization order, then unmaps the entire group. Keeping every group member
mapped through all finalizers also handles relocation-provider cycles. Stale
handles fail even after a slot is reused. `dlclose` never unmaps startup modules;
their clean physical pages can still be reclaimed and refaulted.

Each libc thread lazily allocates runtime TLS blocks. A cached lookup checks an
atomic module incarnation and uses thread-local storage without a syscall or
registry gate; a cache miss allocates under the gate. Reloading a reused slot gets
fresh initialized/zeroed TLS. Existing and future pthreads use the same mechanism.

The bounded `__cxa_thread_atexit_impl` hook supports 128 pending destructors per
thread and pins their module. The destructor and DSO marker must belong to that
same module. Normal thread exit invokes callbacks before dropping their pins;
blocks without callbacks are reclaimed on replacement or thread retirement.
Raw clone TCB prefixes are not full libc thread records.

Libc fork locks the loader before the thread registry and other libc state.
A foreign thread's unfinished constructor/finalizer makes fork fail with `EAGAIN`;
waiting would risk deadlock on application code. The child preserves its calling
thread's TLS, discards vanished siblings without running their destructors, drops
their module pins, and rekeys its private loader registry. Exec starts fresh.
Applications must still obey the normal libc fork and callback restrictions.

`exit` runs the calling thread's TLS destructors and runtime-library finalizers,
even with open handles, before startup-library finalizers. Exit keeps mappings
until kernel address-space teardown; `_exit` does not run these callbacks.
Application-registered `atexit` functions or other callback pointers do not pin a
library: applications must unregister or retain a handle through their use.

## Validation

`make test` includes production parser/relocation and registry tests under
ASan/UBSan. They cover malformed metadata, transactional source cleanup, RELRO
padding/overflow, opaque identity reuse, capacity and destructor/dependency pins.

`test-image-layout` checks shared kernel/loader geometry validation under sanitizers.
`test-sdk` and `test-sdk-uefi` cover disk-backed shared-libc startup, dynamic TLS,
IFUNC, independent execs, sparse plugin/BSS touches, read-only metadata ceilings,
descriptor attenuation/closure and ETXTBSY. Disk-exec tests compare physical
frames in independently created spaces, verify private COW/zero tails, and retain
lazy sources through split/fork/detach. Bootstrap VM tests sweep image-region
allocation failures and verify atomic rollback; unavailable-source tests verify
object-fault classification without publishing substituted bytes.

`test-process-info` and `test-process-info-uefi` execute the dynamic child loader
suite in production builds. The same suite runs during `test-userspace` self-tests.
It covers recursive construction, concurrent opens, local/global scopes, TLS in
preexisting/new threads, fork, foreign-constructor fork refusal, TLS-destructor
pins, stale handles, actual executable unmapping, fresh reload and exit finalizers.
Disk-exec and privileged-exec tests qualify shared startup helpers and source
contracts. Service execution tests cover libc lifecycle hooks under AUTO, required
hardware waits and masked fallback. Emulator checks do not qualify physical N100
loading or complete ELF/POSIX conformance.
