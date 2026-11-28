# Internet addresses and libc name resolution

Libc supplies `<netinet/in.h>`, `<arpa/inet.h>` and `<netdb.h>` with IPv4/IPv6
address types, byte-order conversions, `inet_pton`/`inet_ntop`, legacy
`inet_aton`/`inet_addr`/`inet_ntoa`, and `getaddrinfo`/`getnameinfo`.
These source interfaces do not establish Linux/BSD binary ABI compatibility.
The separate [UDP socket layer](network-udp.md) supplies IPv4 and IPv6 datagram I/O through
an explicitly selected provider. [TCP](network-tcp.md) and the
[DNS resolver](network-dns.md) and [IPv6/DHCPv6](network-ipv6.md) are integrated.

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

## Name resolution and ownership

`getaddrinfo` returns independently owned lists released with `freeaddrinfo`.
The result pointer is cleared before validation and remains null on failure;
partial allocations are reclaimed. Numeric inputs bypass DNS and hosts-file I/O.
Null node selects loopback, or wildcard addresses with AI_PASSIVE. Numeric ports
are bounded to 65535. IPv6 numeric `%scope-id` accepts numeric scope IDs only.
AI_CANONNAME supplies the first result's canonical name; its variable-length
storage belongs to that allocation, rather than being repeated in every node.

Hostname lookup reads `/etc/hosts` in the calling process's current filesystem
view, matches aliases case-insensitively with DNS label-aware identity, then uses
native asynchronous DNS request FDs through its selected network context.
`localhost` remains available without a provider or readable hosts file. There
is no global libc hosts cache, ambient provider selection or NSS plugin loading.
Missing/inaccessible hosts files permit DNS; malformed inputs and I/O
errors are reported rather than publishing partial matches. Both text databases
are streamed to EOF. Line storage grows as needed, and address storage grows
with matching records. [glibc's file database parser](https://github.com/bminor/glibc/blob/glibc-2.41/nss/nss_files/files-parse.c)
DNS replies use paged resolver reads and follow the DNS wire extent and
configured resolver policy. Result lists can include TCP and UDP variants for each address.

When both families are needed, libc uses one coupled A/AAAA request. Both
questions use the same candidate and DNS scope; a positive answer remains usable
when the other family fails. IPv6 results precede IPv4. AF_INET6
with AI_V4MAPPED returns mapped IPv4 when AAAA has no usable answer, or with
AI_ALL includes both. This is not full RFC 6724 sorting. IPv6 connectivity depends on the selected provider's admitted addresses and routes; IPv4-mapped socket endpoints are not supported.
Search uses the provider's scoped domain policy and one request-wide deadline;
terminal-dot inputs remain absolute. AI_ADDRCONFIG reads configured non-loopback
families from the selected provider and avoids queries for absent families.
The query works in capability mode and returns an empty mask when the provider
is absent or retired. An IPv4-only view can return mapped addresses when
AI_V4MAPPED is requested. IDNA and interface-name zone IDs remain unimplemented.
DNS presentation escapes preserve
literal dots/NULs in labels; raw Unicode input is rejected without IDNA conversion.

Named services use the caller's `/etc/services`, respecting TCP/UDP aliases and
ports independently. Missing names return EAI_SERVICE; AI_NUMERICSERV rejects
nonnumeric service strings with EAI_NONAME. No built-in service database competes
with the file; fresh disk roots include small http/https/domain entries.

`getnameinfo` uses hosts then IPv4/IPv6 PTR lookup, including IPv4-mapped IPv6
addresses. Missing names fall back to numeric text unless NI_NAMEREQD is set.
Named services use `/etc/services` unless NI_NUMERICSERV is set. Both output
capacities are checked before either output is copied. NI_NOFQDN does not shorten
remote names; no local DNS-domain setting exists yet. Existing explicit
NI_NUMERICHOST behavior bypasses reverse lookup even with NI_NAMEREQD.

Native timeouts/unavailable/resource results map to EAI_AGAIN, negative DNS
answers to EAI_NONAME, invalid replies to EAI_FAIL and syscall failures to
EAI_SYSTEM with retained errno. Interrupted reads close their request descriptors
and return EAI_SYSTEM/EINTR. There is no legacy gethostbyname/gethostbyaddr API yet.

## Validation and references

`make test-libc-network` runs production code under ASan/UBSan, API boundary
tests, and 50,000 deterministic differential rounds against host libc with
guard-page checks. `test-userspace` runs the same API cases inside Tunix.
`test-netdb-lookup` adds controlled production-libc hosts/services, DNS/PTR,
mapping and error tests under ASan/UBSan. The NIC matrix exercises actual dual-family
lookup, PTR and capability-mode libc calls through network-srv. The HTTP fixture
adds NIC/NAT hostname downloads. These are functional tests, not DNS scaling evidence.

Implementations were written for Tunix after reviewing
[musl network code](https://git.musl-libc.org/cgit/musl/tree/src/network),
[FreeBSD inet_pton](https://github.com/freebsd/freebsd-src/blob/main/lib/libc/inet/inet_pton.c)
and [glibc getaddrinfo](https://github.com/bminor/glibc/blob/master/nss/getaddrinfo.c).

Hostname integration is original Tunix code with the pinned
[FreeBSD KAME getnameinfo](https://github.com/freebsd/freebsd-src/blob/646a485c3b2f08906b3a75da656da3466438e758/lib/libc/net/getnameinfo.c)
as a semantic reference; no additional upstream implementation was copied.
