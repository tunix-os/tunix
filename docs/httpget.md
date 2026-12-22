# Plain HTTP downloads

`httpget` is a small native HTTP/1.x file-fetching tool, installed in `/bin` and
`/recovery/bin`. It uses libc TCP sockets, including eligible shared-memory data
I/O to `network-srv`, and ordinary kernel-backed filesystem writes. No special
service role, raw NIC access or configuration authority is required to download.

```text
httpget [-4|-6] [-o FILE] [--address IP] [--timeout SECONDS] http://HOST[:PORT]/PATH
```

| Option | Behavior |
| --- | --- |
| `-o FILE` | Select an output path. Otherwise use the last URL path component in the current directory, or `index.html` for a directory URL. The query string is excluded. |
| `-4` or `-6` | Restrict lookup and connection attempts to one address family. By default the resolver uses the provider's configured families. |
| `--address IP` | Connect to the supplied numeric address while preserving the URL hostname and port in the HTTP Host header. |
| `--timeout SECONDS` | Set send/receive inactivity timeouts from 1 to 3600 seconds (default 30). Transfers may run longer while making progress. |

The client reports progress every 16 MiB and the final byte count. SIGINT and
SIGTERM abort the download and remove its temporary output.

Hostnames use libc and the selected `network-srv` DNS policy. Demo learns the QEMU
forwarder at `10.0.2.3` from DHCP. `ip dhcp show en525400123456` shows the lease
and its DNS servers. `ip dns show` inspects static policy and `ip dns load` applies
`/etc/network/resolver.conf`. Numeric URLs bypass DNS. To download by name:

```sh
httpget -o /home/image.iso http://MIRROR_HOST/path/image.iso
```

Replace the hostname and path with the intended download URL. To override DNS
for a particular request:

```sh
httpget --address SERVER_IPV4 -o /home/image.iso http://MIRROR_HOST/path/image.iso
```

Replace both placeholders with the intended mirror's address/name. On Linux,
`getent ahostsv4 MIRROR_HOST` can obtain its current IPv4 addresses. The utility
accepts only plain `http://` URLs. It reports redirects and their Location but
does not follow them; use a final HTTP download URL. There is no TLS, resume,
proxy, authentication, decompression or wget/curl compatibility promise.

IPv6 literal URLs require brackets, for example `http://[2001:db8::2]:8080/file`.
For a scoped IPv6 address, pass `%interface-id` in the numeric override. URL
zone IDs are unsupported.

## QEMU Internet access

`make demo` defaults to QEMU user-mode networking (NAT, with no host
interface/route changes). Its fresh root enables DHCP to acquire the address,
gateway and DNS servers. The default 16 GiB [ext4 root](ext4.md)
provides room for ISO downloads.

```sh
make demo
```

`make demo` recreates the selected root image each time. To retain downloads
across boots, subsequently use the same production profile and disk without reset:

```sh
make run BUILD_DIR=build/demo ROOT_DISK=1 ROOT_IMAGE="$PWD/build/demo/data/root.img" \
  SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0 ROOT_BOOT_TEST=0 QEMU_NETWORK=user
```

`ROOT_SIZE_MB` affects creation/reset only; it never resizes an existing image.
The supported creation range is 128–32768 MiB; Make targets default to 16384
(16 GiB). Standalone image-tool/test fixtures retain a 128 MiB default. Allow space for the OS
as well as the ISO. `demo-update-tools` updates existing managed binaries without
reformatting; a fresh image contains `httpget` automatically.

`make demo QEMU_NETWORK=isolated` retains the isolated hub and loopback-only
configuration. Ordinary `make run` still defaults to that isolated backend.
`QEMU_NIC=0` also omits the generated physical-interface stanza.

For an older root without the generated NAT policy, configure the card manually:

```sh
ip addr add 10.0.2.15/24 dev en525400123456
ip link set en525400123456 up
ip route add default via 10.0.2.2 dev en525400123456
```

For that older root, alternatively persist this stanza in `/etc/network/interfaces`, retaining the
existing loopback stanza, then run `ifup -a`:

```text
auto en525400123456
iface en525400123456 inet static
    address 10.0.2.15/24
    gateway 10.0.2.2
```

These addresses apply to `QEMU_NETWORK=user`, not arbitrary physical networks.
TCP's atomic DF traffic does not wait for the separate non-atomic IPv4 recovery
interval. The default card remains protected by the reviewed IOMMU/MMIO policy.
Use `shutdown` to finish a persistent disk-root session cleanly.

## Transfer and failure contract

The client streams through a fixed 32 KiB receive buffer and a 64 KiB output
buffer on the heap, with 64-bit length counters;
it never allocates the whole response. Header/trailer sections are bounded to
64 KiB and individual lines to 8 KiB. Accepted HTTP 200 bodies use Content-Length,
chunked transfer coding or connection-close delimiting. Content encoding must be
absent or identity. Duplicate Content-Length, conflicting framing, unsupported
transfer codings, malformed chunks and premature EOF for a declared length fail.
Parsing is based on [RFC 9112](https://www.rfc-editor.org/rfc/rfc9112.html), with
explicitly bounded/minimal feature support rather than a general browser parser.

Output is created exclusively as `FILE.part`, flushed, closed, and renamed to
`FILE` only after successful framing completion. An existing `FILE.part` is never
reused or removed; an existing final file stays intact on a failed download.
A successful download replaces the final pathname. Errors remove only the partial
file created by this invocation. There is no automatic replay or resumption.

Close-delimited HTTP cannot distinguish every server-side truncation from intended
EOF. Plain HTTP also provides no authenticity. Verify an ISO against the publisher's
trusted checksum before using it. Successful completion is not a filesystem
crash-consistency promise for an unclean machine reset.

## Validation

`make test-httpget` runs the production client under host ASan/UBSan against a
fragmenting local HTTP peer: binary payloads, interim responses, Content-Length,
chunked/trailers, orderly EOF, overflow/truncation, conflicting headers, redirects,
timeouts, existing partial-file refusal, URL injection and original-file preservation.

`make test-httpget-live` and `test-httpget-live-uefi` fetch an 8 MiB binary through
QEMU NAT, the protected NIC driver, `network-srv`, libc and the native client into
a file under `/home`. They also test chunked output and truncated-response refusal,
then read back exact bytes after stopping the VM and run e2fsck. The peer listens
only on the host loopback interface; these tests do not fetch an external ISO or
qualify multi-gigabyte transfers or a physical NIC.

## Diagnosing throughput

Add `--stats` to report elapsed, receive, write and final-fsync nanoseconds,
application byte count and call counts. These are wall times, including waits
and scheduling, not CPU attribution; service work may overlap. `--discard`
parses the same response without creating or changing a file, isolating the
receive path. `--write-buffer BYTES` selects bounded output batching (0 through
1048576 bytes, default 65536); zero selects immediate per-receive writes. Neither option
changes HTTP framing validation or successful-file flush/rename semantics.

```sh
httpget --stats --discard --address SERVER_IPV4 http://MIRROR_HOST/path/image.iso
httpget --stats --write-buffer 65536 --address SERVER_IPV4 -o /home/image.iso http://MIRROR_HOST/path/image.iso
```

Compare the same payload and repeat measurements: a single receive stall can
dominate a short run. The local fixture supports `HTTPGET_PROFILE=1` on the 9950X:
it pins two vCPUs to 1/2 and QEMU helpers to 0/8/16/24, records affinity and an
Ethernet pcap, and interleaves two repetitions of discard, immediate writes and
64-KiB writes. `HTTPGET_NIC=virtio` selects the alternative reviewed NIC for this
fixture. Run profiles sequentially without concurrent builds or stress. These
are end-to-end diagnostics, not hardware-wait qualification or physical-NIC
performance results. Evidence lives under `build/busybox-root/httpget-results/`.

## TCP log transfer

`netcat [-w SECONDS] IPv4 PORT` relays stdin to a numeric IPv4 TCP peer and
its replies to stdout. It supports binary data, partial transfers and independent
half-closes; stdin EOF sends FIN while replies continue until peer EOF. `-w`
sets the connect/idle timeout (1–3600 seconds, default 30). A failure can follow
partial delivery: the command does not reconnect or replay. There is no listener,
UDP, name resolution or TLS support. Use only a trusted diagnostic LAN.

For a host-side TCP receiver on port 8772, a native upload is:

```sh
netcat -w 10 192.168.1.104 8772 < /var/log/kernel-00.log
```

Retain disk logs until the receiving host verifies the byte count/hash. This
ordinary socket client follows the same service-backed libc dispatch as
`httpget`; it requires no privileged NIC or filesystem grants. Both embedded
recovery and new or updated disk images include it. `make test-netcat` checks
binary duplex transfer, EOF ordering, early peer FIN, timeouts and errors using
the production relay against host TCP sockets. Native testing is separate.
