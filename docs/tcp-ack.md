# TCP acknowledgement policy

`network-srv` keeps ACK state inside each connection's logical owner. Runtime
configuration changes use the existing provider generation and owner checkpoint;
there is no new kernel socket ABI, packet worker, CPU pin or notification path.

## Delayed ACKs

The default delays the first ordinary ordered bulk data segment by at
most 20 ms. A second segment forces an ACK. FIN, short PSH-marked data, duplicates,
reassembly and zero-window cases keep prompt feedback. A successful outgoing
data/FIN ACK also retires a pending standalone ACK. Failed output retains the
obligation, not a fabricated completion; credit return retries it. Expiring a
delayed ACK clears its timer before retry, avoiding an expired-timer busy loop.

The deadline participates in the owner's existing earliest-deadline wait. Idle
connections do not poll. Changing policy cannot postpone an existing ACK;
disabling delay flushes it. Application requests refresh the connection's time
snapshot before assigning new timestamps or timers.

## Window updates

The policy adapts the pinned FreeBSD tcp_output receiver-window rules. Track
the last successfully published ACK/window, preserve its right edge, and avoid
opening a tiny window when space is below both one MSS and a quarter of the
prepaid receive capacity. FIN closes the receive window permanently.

Application consumption no longer sends an independent ACK after every read.
A meaningful zero-window reopening is advertised promptly. Otherwise, standalone
updates require substantial recovered space: generally two MSS and a quarter
of the buffer, with the reference's low-window/small-buffer and half-buffer
conditions. A pending delayed ACK carries small window growth; substantial reopening
overrides the delay so a peer cannot stall at the previous right edge. Ordinary
data ACKs also carry the current window. No additional data is consumed or
acknowledged merely because a read offer was prepared or cancelled.

## Runtime controls

| Control | Default | Range | Meaning |
| --- | ---: | ---: | --- |
| `net.tcp.delack_us` | 20000 | 0–200000 us | Zero selects immediate data ACKs; positive values bound a first-segment delay |
| `net.tcp.window_updates` | 1 | 0–1 | Coalesce standalone window updates and apply nonshrinking/SWS window selection; zero selects legacy per-consume updates |

Configuration rights are required. The settings belong to the selected exact
network provider incarnation and reset on restart. They affect existing and
future connections at the next owner checkpoint. The 0/0 combination supports
controlled comparisons; it does not change socket permissions or DMA retirement.

## Reference and validation

The reference is `third_party/freebsd-net/upstream/sys/netinet/tcp_input.c`
(DELAY_ACK) and `tcp_output.c` (window update and selection), at the revision in
`sources.json`. Original BSD notices remain in the adaptation. See TCP-PORT.md
for native substitutions; this is not a port of FreeBSD's complete TCP stack.

Host connection tests cover first/second-segment ACKs, deadline boundaries,
piggybacking, duplicate/reorder/FIN/short input, policy changes, output pressure,
the Slirp 1440-byte/1460-MSS case, sequence wrap, nonshrinking windows, zero-window reopening and substantial window growth
overriding a pending delayed ACK. Live management tests cover authority, bounds and owner publication. Linux/FreeBSD peer and
Intel/AMD BIOS/UEFI NIC tests qualify the production policy separately from
throughput measurements.

## November 9 QEMU measurements

The two-vCPU 9950X/e1000e NAT fixture measured 64-MiB discard at
2.048/1.952 s and buffered ext2 output, including fsync, at 2.090/2.144 s.
The fast-clock-only samples were 2.490/2.331 s and 2.386/2.492 s, respectively.
These are sequential run comparisons, not a simultaneous Linux VM comparison.
Services and drivers remained scheduler-managed; only host benchmark placement
was pinned. The capture recorded 205,793 pure ACKs for 326,256 received frames
across seven large flows (about 0.63 ACK/frame). Bytes, truncated-response file
preservation and readonly fsck passed. Compact evidence, placement and wire
counts are in `build/httpget64-ack/`.

## November 9 native N100 comparison

Fast clocks stayed enabled during three alternating legacy (0/0) and default
(20000/1) pairs in one qualified boot. Each pair downloaded 64 MiB to discard
and then to ext2 with fsync. No service/driver affinity or profiling was enabled.

| Operation | Legacy median | Default median |
| --- | ---: | ---: |
| Discard | 6.262 s | 6.192 s |
| Buffered ext2 output | 6.382 s | 6.298 s |
| TX completions per pair | 124474 | 54446 |
| IRQs per pair | 100191 | 73993 |

Traffic/interrupt reductions are substantial, but download improvement is only
about 1%, within the observed variation. Fresh Linux curl samples over the same
Wi-Fi-backed server path were 2.687/2.748/2.709 s. The remaining native throughput
gap is unresolved; these measurements do not establish copied NIC hints or any
single stage as its cause. Linux readback verified the final 64-MiB SHA-256,
matching installed payload, clean readonly fsck and a fresh error-free kernel
log. Evidence is in `build/rtl8169/ack-native-20261109.json` and its summary.
