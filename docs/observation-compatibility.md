# Optional observation source adapters

`make compat-observe` builds `libtunix-observe.so` and `.a`. The DSO is available
in embedded /lib and newly created ext2 roots, but is loaded only on request.
Existing persistent roots are preserved; the copy in `/recovery/lib` is available
after booting an updated kernel. Installing an updated /lib into an existing
root remains an explicit maintenance action.

Ports opt into `userspace/compat/include` ahead of the native headers and either
link the archive or use the native runtime loader. These headers are not added to
the ordinary libc include path. The library uses the application's native libc
and typed hardware-query ABI; it adds no service identity or hardware authority.
This is source compatibility, not Linux/BSD binary compatibility.

Implemented functions:

- GNU `get_nprocs()` returns the native online CPU count. Unlike glibc's customary
  fallback, a denied/unavailable query returns -1 with errno; it never fabricates
  a successful count. Configured/offline CPU counts (`get_nprocs_conf`), Linux
  `struct sysinfo`, memory totals and load averages are not implemented.
- BSD `sysctlbyname()` supports read-only `hw.ncpu`, `hw.model` (CPU 0's advertised
  brand), `hw.machine`, `hw.machine_arch` and `hw.byteorder`. Machine strings are
  `amd64`. Unknown names return ENOENT; writes return EPERM. Numeric MIBs,
  sysctlnametomib and kernel policy mutation are not implemented.

For size-only BSD queries, the returned size includes a string's trailing NUL.
Short buffers receive a prefix, report bytes copied and return ENOMEM. Pointer
access uses Tunix's recoverable copy helper and returns EFAULT; a failed copy may
have changed a prefix. Queries are stateless and preserve the native authorization
check, even if the adapter was loaded before confinement. Incomplete native data
returns EAGAIN. Fixed architecture responses also pass that authority gate.

The reference contracts are the [GNU processor-resource documentation](https://sourceware.org/glibc/manual/latest/html_node/Processor-Resources.html)
and the [FreeBSD sysctl manual source](https://github.com/freebsd/freebsd-src/blob/releng/14.3/lib/libc/gen/sysctl.3).
These sources inform the interface; no upstream implementation was copied.

`test-compat-observe` runs the production adapter against controlled native-query
responses under ASan/UBSan. Production process-info BIOS/UEFI tests dynamically
load it, compare both API families with native counts, test pointer/size errors,
fork into confinement and unload after quiescence. These checks qualify this
small subset, not a complete upstream utility port.

The remaining compatibility stage is a supervised read-only filesystem service
and selected /proc and /sys views. It must use fixed publication authority,
credential-filtered observations, bounded per-open snapshots and explicit peer
retirement. It must not put userspace IPC beneath VFS namespace or descriptor
locks. Full upstream source-port validation follows those views.
