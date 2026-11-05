# Internet address and numeric resolver APIs

Libc supplies `<netinet/in.h>`, `<arpa/inet.h>` and `<netdb.h>` with IPv4/IPv6
address types, byte-order conversions, `inet_pton`/`inet_ntop`, legacy
`inet_aton`/`inet_addr`/`inet_ntoa`, and numeric `getaddrinfo`/`getnameinfo`.
These source interfaces do not establish Linux/BSD binary ABI compatibility.
The separate [UDP socket layer](network-udp.md) supplies IPv4 datagram I/O through
an explicitly selected provider; TCP, IPv6 packet I/O and DNS remain separate work.

## Conversion contracts

`inet_pton` accepts strict dotted decimal IPv4 and compressed IPv6, including an
embedded IPv4 tail. IPv4 leading zeros, whitespace, IPv6 brackets and zone suffixes
are rejected. Invalid text returns zero without modifying the destination;
unsupported families return -1 with EAFNOSUPPORT. `inet_ntop` emits lowercase
IPv6, compressing the first longest run of at least two zero words. Insufficient
capacity returns ENOSPC without partial output. IPv4-mapped IPv6 uses a dotted tail.

The legacy IPv4 parser accepts one through four components, octal and hexadecimal,
with checked widths. Only whitespace may follow the address. `inet_ntoa` uses a
thread-local buffer overwritten by that thread's next call; prefer `inet_ntop`.
Short variable-length parsing is scalar; byte swaps use compiler intrinsics.
There is no useful bulk SIMD workload here to justify a separate dispatch path.

## Numeric resolution and ownership

`getaddrinfo` returns independently owned lists released with `freeaddrinfo`.
The result pointer is cleared before validation and remains null on failure;
partial allocations are reclaimed. Results are bounded to four entries: IPv6
and IPv4, each with TCP stream and UDP datagram variants unless hints narrow them.
Null node selects loopback, or wildcard addresses with AI_PASSIVE. Numeric ports
are bounded to 65535. AI_V4MAPPED and numeric IPv6 `%scope-id` are supported;
AI_CANONNAME supplies a normalized numeric name on the first result only.

No DNS, hosts/services database or interface-name lookup is implemented yet.
Names requiring a provider, AI_ADDRCONFIG, and required reverse lookup return
EAI_SYSTEM with ENOSYS. AI_NUMERICHOST rejects nonnumeric input with EAI_NONAME;
nonnumeric services return EAI_SERVICE, or EAI_NONAME with AI_NUMERICSERV.
`getnameinfo` otherwise returns numeric host/service text, checking both output
capacities before copying. These explicit limits will be replaced by scoped
network-service operations, not ambient access to a global resolver.
Explicit NI_NUMERICHOST bypasses reverse lookup even with NI_NAMEREQD.

## Validation and references

`make test-libc-network` runs production code under ASan/UBSan, API boundary
tests, and 50,000 deterministic differential rounds against host libc with
guard-page checks. `test-userspace` runs the same API cases inside Tunix.
This validates address conversion and numeric resolution, not packet processing.

Implementations were written for Tunix after reviewing
[musl network code](https://git.musl-libc.org/cgit/musl/tree/src/network),
[FreeBSD inet_pton](https://github.com/freebsd/freebsd-src/blob/main/lib/libc/inet/inet_pton.c)
and [glibc getaddrinfo](https://github.com/bminor/glibc/blob/master/nss/getaddrinfo.c).
