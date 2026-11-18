# USB and keyboard input

Tunix keeps xHCI, USB enumeration, DMA ownership and transfer retirement in the
kernel. A build-authenticated input service interprets HID reports, maintains a
US keyboard layout and repeat/lock state, and sends bytes directly to the signed
terminal service through a private shared ring. The terminal owns canonical/raw
processing, echo and signal generation; kernel foreground/process authority is
unchanged. Applications use their ordinary terminal descriptors, not raw keys.

The input/terminal services also serve PS/2-only builds. `USB_BOOT=1` enables
the additional USB hardware transport; it is opt-in. The initial reviewed providers are
QEMU's exact MSI-only qemu-xhci fixture and the explicit AZW N100 board handoff.
Virtual USB fixtures exclude concurrent managed NIC grants. The explicit N100
network profile supports its reviewed Realtek NIC alongside kernel USB/NVMe
owners under the retained board handoff; see [native NIC support](rtl8169.md).
It does not bypass device-group ownership or assign the physical xHCI controller
to userspace. See [hardware delegation](hardware-delegation.md).

The separate [hardware observation inventory](hardware-observation.md) copies device
metadata for `lsusb`, including hubs and devices without supported class drivers.
It covers managed USB2 transports only and grants no access to input reports,
USB controls or transport handles. Observation IDs are distinct from report handles;
slot reuse gets a new ID and generation changes invalidate paginated queries.

## Boundaries and lifetime

Hard IRQ work acknowledges the controller and wakes its permanent scheduler-managed worker.
The worker owns command/control transfers, copies completed interrupt reports,
rearms IN transfers and checks root/hub attachment at 100-ms intervals. There
are two controller slots, eight devices per controller and four HID interfaces
per device. USB 2 hubs support up to 15 ports and five route tiers; configuration
and report descriptors are limited to 4096 bytes. USB 3 device protocols, other
host controllers, isochronous streaming and USB storage are not implemented.

Interface identifiers carry monotonic generations. Disconnect closes publication
before Disable Slot, and only successful command completion permits slot/buffer
reuse. Unknown completions, malformed devices and uncertain hardware completion
currently contain the whole controller, retaining DMA backing and IOMMU mappings.
General endpoint-error recovery is not implemented. A confirmed root-port
disconnect closes that port's devices before event draining; owned IN/control/OUT
completions also recheck connection state to cover removal during a drain.
They retain pending rings until successful Disable Slot and do not rearm or
publish reports. Old closed incarnations retire deepest-first even if a rapid
reconnect makes the port appear connected again. Unrelated ports remain live.
A child disconnect behind a still-connected hub is not covered by this new
root-port completion rule. Rejected runtime events log
controller/slot/endpoint, event type/completion code, residual, DMA pointer, raw
control bits, root-port status and retirement state before containment. Endpoint Not Enabled notifications
for known closing endpoints can describe a doorbell racing disable; they never
complete a transfer or authorize reuse.

The input role (ID 5, UID/GID 4) has one controlled instance and no controller
register, DMA or IRQ grants. Its process-bound API supplies immutable descriptor
snapshots, a 64-event copied report queue and sixteen asynchronous HID Output
request slots. Overflow explicitly requires key-state reset and inventory rescan.
Output requests use the interface's interrupt OUT endpoint when present or HID
SET_REPORT otherwise. Arbitrary setup packets, endpoint selection and physical
addresses are not user inputs. Running output requests retain their ledger slots
through consumer death until the controller finishes; reconnect never replays
unknown requests. Init has launch/status authority, not raw-input authority.

The input/terminal link has three independently protected pages: kernel-written
control, input-written producer and terminal-written consumer. Its 128 records
hold at most eight bytes each. Neither peer can alter the other's page. Both
processes must have private address spaces. Fork inherits permanently closed
aliases; exec/exit closes both sides, fences mappings and leaves cached pointers
on inert backing. Reconnection allocates fresh mappings and identity. There is
one console seat; this is not a public input subscription mechanism. Ordinary
applications cannot enroll. Common service mapping limits also bound repeated
service reconnects; no unbounded address-space or backing growth is promised.

The input owner observes a kernel change sequence before scanning reports,
peer state and LED completions. A full batch rescans immediately. Otherwise
the owner waits for a sequence change or the next key-repeat deadline. Link
enrollment and retirement also advance the sequence. The physical terminal
arms its shared consumer word, then rescans the producer and loss counters.
A racing publisher sees the armed word and latches a VT-lane kick. Direct
clients use their existing binding wait handshake. Cursor phases and exposed
read leases supply absolute deadlines. Older producers that lack the wake
handshake retain the bounded 1 ms fallback.

## Keyboard behavior

The HID parser accepts bounded keyboard arrays/bitmaps, report IDs, modifiers,
rollover and LED output layouts. It rejects unsupported long items, delimiters
and layouts rather than guessing. Non-keyboard HID interfaces remain unexposed
to applications. Multiple keyboard states are merged before applying modifiers.
Rollover preserves the prior valid state until a valid report arrives. Overflow,
malformed input and peer loss clear key/repeat state and discard incomplete input.

The initial layout provides letters, digits, punctuation, control characters,
Alt prefixes, cursor/editing keys, Caps/Num/Scroll Lock and bounded repeat
(500-ms initial delay, 33-ms interval; no catch-up burst). One safe LED output
report per keyboard is supported. Keyboard arrays may declare logical selectors
beyond their usage set; such selectors are rejected at report time, without
rejecting the keyboard's declared keys. LED-page Generic Indicator (0x4b) is
explicitly kept off when sharing a report with lock LEDs; other unsupported
output usages still prevent writing the report. See [HID 1.11](https://www.usb.org/sites/default/files/hid1_11.pdf)
and [HID usage tables, LED page](https://www.usb.org/sites/default/files/hut1_12.pdf). Function keys, alternative layouts and more
complex HID collections remain future work.

The PS/2 IRQ worker publishes normalized keyboard snapshots
into the same input-srv path, suppressing hardware typematic. Its initial
snapshot carries six ordinary keys plus modifiers; PS/2 LED output is not yet
implemented. Layout, navigation sequences and repeat always belong to input-srv;
there is no separate kernel ASCII keymap for PS/2-only builds.

## Validation and native bring-up

- `make test` includes descriptor, ring, context, report-generation, output-lifetime,
  HID, layout and PS/2 state sanitizer tests.
- `make test-usb-runtime` / `test-usb-runtime-uefi` check signed-consumer delivery,
  stale handles, peer retirement/re-enrollment and three USB unplug/replug cycles.
  Use `USB_TEST_HUB=1` for a four-port hub and `USB_TEST_PS2=1` to also remove the
  USB keyboard and execute a command through PS/2 using the same input service.
- `make test-usb-keyboard` / `test-usb-keyboard-uefi` exercise canonical editing,
  raw reads, signals, EOF, display and direct-read lifetime with PS/2 absent.
- `make test-usb-shell` / `test-usb-shell-uefi` exercise BusyBox commands, editing,
  Ctrl-Z, foreground resume, Ctrl-C and clean shell exit with PS/2 absent.
- Select `IOMMU_TEST_VENDOR=intel` or `amd`; run VM tests sequentially. Evidence
  is retained under BUILD_DIR/usb-runtime/results or BUILD_DIR/usb-input-results.

`make usb-hardware-uefi` builds an isolated production USB/BusyBox payload at
`build/usb-hardware/images/tunix-usb-shell.efi`. It explicitly opts into the exact
N100 board provider, retains restricted firmware graphics, and enables no storage
or general device grants. It neither installs a bootloader nor changes a boot
entry. Deploy only through the established one-time GRUB workflow after reading
[native qualification](n100-hardware.md). The firmware framebuffer is a temporary
kernel-owned arrangement; native graphics and userspace display isolation remain
separate work. Hardware qualification status belongs in that report.

The 2026-10-30 functional matrix passed runtime generation/retirement checks,
USB-only canonical/raw input and BusyBox job control on BIOS and UEFI with both
VT-d and AMD-Vi. Runtime tests synchronize the fork probe before killing the
input service and retry EAGAIN within a fixed bound while the reaper releases
its retained instance charge. Host sanitizer tests and MWAITX/AUTO/masked service
execution passed separately. These are emulator functional results; native shell input/job control and LED transfer completion are recorded in
[n100-hardware.md](n100-hardware.md). Physical reconnect remains pending.
