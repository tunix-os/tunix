# Native runtime loading

`<dlfcn.h>` provides `dlopen`, `dlsym`, `dlclose` and thread-local, consuming
`dlerror`. This is a native source-port interface, not Linux or BSD binary
compatibility. It requires a program started by `/lib/ld-tunix.so`; existing static
programs, including BusyBox, do not acquire a second libc through a plugin.

The [native SDK](ports.md) links ordinary dynamic programs and libraries to one
`/lib/libc.so.1`, with a shared allocator, thread registry, errno and loader state.
Libc is a startup dependency and uses initial-exec TLS for its own fast paths;
runtime plugins retain global-dynamic TLS. Existing bundled dynamic fixtures
still supply libc from their executable and must not link a second runtime.

Build a native dynamic PIE with exported application symbols, SysV hash tables, eager
relocations and GNU SHSTK properties, as in the `child.elf` rule in
`mk/userspace.mk`. Build plugins with `-fPIC` and the same native ABI. Legacy
fixtures export libc from the executable; SDK applications use shared libc.
Plugins must not bundle an independent libc runtime.

## Lookup and admission

`RTLD_NOW` is required. `RTLD_LOCAL` is the default; `RTLD_GLOBAL` publishes the
object and its declared dependency closure. `dlopen(NULL, RTLD_NOW)` returns a
handle for the main/global scope. `dlsym(RTLD_DEFAULT, name)` searches that scope;
an ordinary handle searches its object and declared dependencies. Relocation
provider pins preserve lifetime without exposing extra names in handle lookup.
Handle lookup uses breadth-first declared dependency order with its root first.
Default lookup preserves global load order across slot reuse. This is not a claim
of complete ELF interposition compatibility. Exported pointers do not themselves create a lifetime reference.

`DT_NEEDED` uses basenames searched in `/lib`, then `/usr/lib`. Only ENOENT on
the first path permits fallback; admission and permission failures are retained.
Runtime dlopen also accepts explicit absolute module paths in the caller's
filesystem view. No environment paths or arbitrary directories are searched
automatically. Image sources use
`O_TUNIX_IMAGE`, preserving filesystem permission checks and stable source bytes.
The libc loader refuses runtime loads for active authenticated service roles.
This is a supported-loader policy, not kernel-enforced executable-code sealing:
anonymous executable mappings and transitions from writable to executable memory
remain possible through native VM calls, subject to W^X. A compromised role still
has only its kernel-enforced grants and ceilings; image authentication does not
attest every instruction subsequently executed by that process. Confined callers cannot
open new pathname sources; loading does not create filesystem authority. The
existing secure-exec search and credential rules also apply to runtime loads.
Cross-process `CLONE_VM` peers cannot operate another process's loader registry.

The interpreter publishes a read-only startup graph through native auxv tag
`0x54550003`, separate from startup TLS and checked-copy tags. Startup objects
remain permanent. Runtime staging reuses checked ELF metadata, relocation and
protection helpers, but returns errors and releases provisional mappings instead
of terminating the caller. Constructors execute only after the whole new graph
has relocated, passed callback checks and received final W^X/RELRO permissions.
Valid RELRO padding within a segment's mapped final page is permitted.

Bounds are 64 total objects (including up to 16 startup objects), 256 live handles,
95-byte library names, 16 MiB source files and 64 MiB mapped image extents per
library. TLS templates are at most 64 KiB, aligned to at most 4096 bytes. Module
and handle identities never wrap or reuse; exhaustion returns an error.

Unsupported features are rejected: lazy binding, `RTLD_NEXT`, `RTLD_NODELETE`,
`dlmopen`, GNU-unique symbols, symbol versions, GNU-hash-only libraries,
REL/RELR, text relocations, preinit arrays, RPATH/RUNPATH and cyclic `DT_NEEDED`
initialization. New runtime modules cannot require initial-exec TLS offsets;
global-dynamic TLS is supported. Existing startup TLS offsets remain fixed.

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

Before final `dlclose`, the application must quiesce all calls into the library,
remove callbacks and stop using its exported code/data/TLS pointers. The loader
cannot discover arbitrary application pointers or active instruction streams.
Handles, dependencies, relocation providers and registered TLS destructors retain
objects. Final close finds the unreachable group, runs finalizers in reverse
initialization order, then unmaps the entire group. Keeping every group member
mapped through all finalizers also handles relocation-provider cycles. Stale
handles fail even after a slot is reused. Startup mappings are never reclaimed.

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

`test-process-info` and `test-process-info-uefi` execute the dynamic child loader
suite in production builds. The same suite runs during `test-userspace` self-tests.
It covers recursive construction, concurrent opens, local/global scopes, TLS in
preexisting/new threads, fork, foreign-constructor fork refusal, TLS-destructor
pins, stale handles, actual executable unmapping, fresh reload and exit finalizers.
Disk-exec and privileged-exec tests qualify shared startup helpers and source
contracts. Service execution tests cover libc lifecycle hooks under AUTO, required
hardware waits and masked fallback. Emulator checks do not qualify physical N100
loading or complete ELF/POSIX conformance.
