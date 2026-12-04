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
gateway and DNS servers. The fresh ext2 root defaults
to 16 GiB, providing room for ISO downloads:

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
an ext2 `/home` file. They also test chunked output and truncated-response refusal,
then read back exact bytes after stopping the VM and run e2fsck. The peer listens
only on the host loopback interface; these tests do not fetch an external ISO or
qualify multi-gigabyte transfers or a physical NIC.

The host tests and native AMD-Vi/BIOS and VT-d/UEFI runs passed on the 9950X.
Both native runs verified all 8 MiB after ext2 writeback and preserved that file
after a truncated replacement attempt. Evidence is under `build/httpget-*.log`
and `build/busybox-root/httpget-results/`.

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

### Bulk-transfer investigation (9950X, QEMU NAT)

An earlier 8-MiB local HTTP peer exposed burst loss in the common NIC transport: it
consumed completed hardware RX descriptors even when no shared receive request
was posted, then discarded those frames. The fix retains completed frames until
credits return. This is bounded backpressure, not additional DMA authority or an
unbounded packet queue. The e1000e/AMD-Vi BIOS comparison used identical affinity,
packet capture and ext2 behavior on both sides of this change:

| 8-MiB operation (two repetitions) | Before RX fix | After RX fix |
| --- | --- | --- |
| Receive and discard | 3.56–4.99 s | 0.38–0.44 s |
| File with 64-KiB batching | 1.40–23.48 s | 1.42–1.45 s |
| Repeated server payload sequence numbers, all seven binary transfers | 51 | 0 |

Virtio alone did not cure the old shared-path bug (one buffered transfer took
12.05 seconds). These small samples establish the observed regression and fix;
they do not establish Internet or physical NIC throughput. Elapsed file times
include replacing a prior file; the first unbuffered file has no prior inode to
reclaim, so its total is not a fair batching comparison. In the fixed runs,
time inside file writes fell from 0.95–0.99 seconds to 0.65–0.72 seconds with
batching; application write calls fell from 2342 to 128. This motivates the
64-KiB default without claiming the filesystem is now fully optimized.

At the time of that investigation, the VFS also issued a duplicate ext2 sync
after each mutation. That historical synchronous implementation has since been
replaced by buffered writes, writeback and explicit synchronization; see
[VM and storage cache](vm-cache.md) for the current contracts. TCP now uses [pooled receive storage, window scaling and autosizing](network-tcp.md#receive-credit-and-autosizing).
QEMU NAT terminates the guest TCP connection, so the remote mirror RTT alone cannot be
used to calculate the guest window limit in this setup.

A single bounded 8-MiB range fetch from the reported Debian mirror on Linux took
1.456 seconds (about 5.49 MiB/s). This is contextual evidence, not a simultaneous
or statistically controlled host/guest comparison; no full ISO was downloaded.
Raw before/after serial, packet and affinity records were retained as
`build/httpget-{e1000-after,virtio-before,rxfix}*`.

The final default-buffer build also passed the pinned virtio/VT-d UEFI fixture:
all seven binary transfers had no repeated server payload sequence numbers,
with exact persisted byte checks and clean e2fsck. Host sanitizer tests cover
buffer sizes from one byte to one MiB, discard mode and incomplete buffered
output; the NIC host test covers credit exhaustion, later delivery and closure.

The updated two-NIC live fixture passed retained starvation bursts, full-CQ
cancellation/drain, concurrent traffic and exact-device restart. Required MWAITX
service execution passed with actual worker/dispatcher hardware attempts and no
PAUSE fallback; AUTO and explicitly masked PAUSE profiles passed separately.
These are functional regressions, not further throughput measurements.

### 64-MiB comparison (2026-11-09)

`make test-httpget-ipv6` and `make test-httpget-ipv6-uefi` exercise the same
file/framing/persistence contract through IPv6 QEMU NAT, including literal and
DNS hostname URLs. These functional runs do not qualify physical LAN speed.

Increase the fixture payload with `HTTPGET_SIZE_MIB` (1–256, default 8):

```sh
make test-httpget-live HTTPGET_PROFILE=1 HTTPGET_SIZE_MIB=64 IOMMU_TEST_VENDOR=amd
```

The fixture enlarges its disposable ext2 image to accommodate replacement files.
Profile mode also records three Linux curl samples from the same HTTP peer,
outside guest timings, in `httpget-linux-baseline.json`.

On the 9950X, two sequential e1000e/AMD-Vi BIOS runs with two KVM vCPUs pinned to
1/2 and helpers on 0/8/16/24 measured:

| 64-MiB operation | Elapsed seconds |
| --- | --- |
| Tunix receive/discard | 2.516, 2.758 |
| Tunix file, default 64-KiB buffering, including fsync | 2.687, 2.929 |
| Tunix file, immediate per-receive writes | 5.650, 5.788 |
| Host Linux curl, local loopback peer | 0.006177, 0.003887, 0.005760 |

No concurrent builds or other benchmark VMs ran during the transfers. Exact
64-MiB persisted bytes, chunked output, preservation after a truncated replacement
and clean e2fsck passed. The guest meets the initial approximately 3.77-second
absolute target. This does **not** establish Linux-equivalent efficiency: host
curl uses loopback without the guest stack/NAT, and the N100 reference uses a LAN
path with a Wi-Fi peer and a slower CPU. The [native Realtek comparison](rtl8169-throughput.md#worker-placement-comparison-2026-11-09)
therefore remains a separate experiment. Immediate small writes are substantially
slower; default buffered file output is close to discard in this fixture.

Compact serial, affinity, hash, fsck and command evidence is retained under
`build/httpget64-e1000/`; disposable disk images and bulk packet traces are removed
after verification. These results qualify neither Internet throughput nor
required hardware-wait execution.

#### Scheduler-managed follow-up

After removing ordinary NIC/network worker affinity, the same 9950X two-vCPU
fixture measured 3.053/2.757 seconds for discard and 3.154/2.930 seconds for
buffered file output. Immediate per-receive file writes took 4.984/5.300 seconds.
All persisted bytes, truncation preservation and readonly fsck passed. These
small samples remain within the initial absolute target and reveal no severe
scheduler regression; they do not establish equal throughput for every workload.
Host vCPU pinning remains a controlled measurement condition; guest service
threads retain scheduler-managed placement. Evidence is in
`build/httpget64-scheduled/`.

A source audit identified repeated packet-path `nic::Client::now()` calls backed
by syscall-based libc `clock_gettime`, plus copied NIC hint traffic. These are
profiling candidates, not measured explanations of the remaining N100 gap.
Measure their cost before changing protocol timing or notification contracts.


#### Kernel-worker follow-up (2026-11-09)

After removing unnecessary kernel worker affinities and narrowing BSP scopes,
the sequential two-vCPU e1000e/AMD-Vi fixture measured 3.036/2.709 seconds for
discard and 3.118/2.964 seconds for buffered file output including fsync.
Immediate per-receive writes took 5.015/5.512 seconds. Host vCPU/helper affinity
was verified, ordinary guest services remained scheduler-managed, and persisted
bytes, truncated replacement preservation and readonly e2fsck passed. Compact
evidence is in `build/httpget64-worker-baseline/`. This retains the earlier
absolute target; host loopback curl is still not a matched Linux VM comparison.

`HTTPGET_OWNER_PROFILE=1` additionally enables the selected provider's runtime
[owner profiler](runtime-tuning.md#network-owner-profiling), records counters
and disables it after the timed comparisons. Use it with `HTTPGET_PROFILE=1`
and retain separate disabled runs to quantify instrumentation overhead.


With ordered TCP buffer copies and redundant ID-fence sampling removed, the
same fixture measured discard **2.841/2.569 s**, buffered output including fsync
**2.966/2.744 s**, and immediate writes **4.800/5.300 s**. Persisted content and
readonly fsck passed. Evidence is in `build/httpget64-bulk/`. The comparable native
N100 median improved to **6.028 s** discard and **5.776 s** file output, versus
its Linux LAN median **2.648 s**. See the
[native profile](rtl8169-throughput.md#scheduler-managed-receive-path-profile-2026-11-09)
for clock/notification costs and comparison limits.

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
recovery and fresh/updated ext2 root images include it. `make test-netcat` checks
binary duplex transfer, EOF ordering, early peer FIN, timeouts and errors using
the production relay against host TCP sockets. Native testing is separate.
