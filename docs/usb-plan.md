# USB implementation checkpoint

Approved scope: implement stages 1–7 autonomously, committing completed stages.
Kernel xHCI/USB ownership, signed userspace HID/input service, direct scoped IPC
into the existing terminal service. Follow hardware-delegation.md; no unsafe
physical assignment or DMA bypass. Controller startup now has an opt-in protected diagnostic; userspace USB remains unimplemented.

1. Define typed controller/device/interface/endpoint and asynchronous transfer
   contracts. Survey actual Linkr descriptors and topology; do not assume boot
   keyboard protocol or a direct root-port connection.
2. Implement kernel xHCI initialization, DMA mappings, command/event/transfer
   rings, contexts, scratchpads, ports and remapped completion interrupts.
3. Implement bounded USB enumeration, composite interfaces, USB 2 hubs,
   disconnect/reconnect and transfer cancellation with proven hardware retirement.
4. Add signed HID/input role, scoped interface/endpoint handles, checked control
   requests and bounded report/completion transport; no raw controller authority.
5. Implement HID keyboard boot/report decoding, modifiers, rollover, repeat,
   LEDs and normalized input; adapt PS/2 without moving IRQ work into userspace.
6. Connect authorized input streams to the terminal service. Preserve foreground,
   signals, canonical/raw processing, peer-loss and overflow/resynchronization.
7. Run sanitizer/parser/lifecycle tests, QEMU USB keyboard tests with Intel/AMD
   IOMMUs, then native Linkr typing, BusyBox editing/job control and reconnection.

Commit each completed stage only with its validation recorded. A cancellation
request, timeout, device removal or dead process does not prove DMA retirement.
Use retained buffers/quarantine on uncertain hardware completion. No hard IRQ
allocation, parser work or blocking; no locks spanning backend waits.

Current state: delegation decision committed as 2fababd. N100 confirmed in Linux
through Linkr at implementation start; the read-only topology survey is complete.
The initial contracts and descriptor boundary parser are present; stage 2 starts with xHCI controller execution.

Stage 1 foundation: internal typed transfer/class contracts and checked descriptor
walker added; make test-usb-descriptors passes ASan/UBSan. Linkr Linux survey
shows 1d6b:0104 high-speed composite gadget, three HID interfaces, bus 3 root
port 3 directly (no external hub). Keyboard is interface 0, class 3/subclass 1/protocol 1 (boot keyboard), report descriptor length 60; IN 0x81 and OUT 0x01 both have max packet 8, interval 4. Interface 1 is non-boot HID (report descriptor 68, IN 0x82, packet 7, interval 2); interface 2 is boot mouse (report descriptor 61, IN 0x83, packet 5, interval 4). Values transcribed from lsusb; native firmware enumeration must still validate them. Do not interpret high-speed bInterval as milliseconds.

Stage 2 controller foundation now includes checked capabilities/protocol port
ownership, command/event rings, atomic multi-TRB transfer-ring publication,
32/64-byte input context construction, scratchpad backing and protected startup.
The diagnostic completes a No-Op command with real remapped MSI, then halts the
controller and disables PCI bus mastering/MSI. Backing and ownership remain
boot-long; it does not yet enumerate devices or provide keyboard input.

`make test-usb-xhci` and `make test-usb-xhci-uefi`, each with
`IOMMU_TEST_VENDOR=intel` or `amd`, qualify the exact QEMU xHCI fixture
(1b36:000d, MSI on, MSI-X off, 16-KiB BAR). Normal builds do not admit it yet.
`make diagnostic-uefi N100_HANDOFF=1 USB_START_TEST=1` selects the native board
probe. It consumes whole-board retained ownership, requires no USB requester
RMRR obligations, and never grants controller access to userspace. Message slots
62/63 are reserved by this diagnostic; simultaneous NIC bindings are refused.

The first native probe stopped before controller startup because the initial
adapter used the strict virtual resolver, which refuses all RMRR-bearing DMAR
firmware. The corrected physical path requires observational per-requester
routing, zero USB reservations and coverage by the consumed board handoff.
A native retry qualified both controllers: 34 scratchpads each, command DMA and
remapped MSI completed, and Linkr enumerated as 1d6b:0104 with 91 configuration
bytes. HID GET_DESCRIPTOR then stalled because it preceded SET_CONFIGURATION.
The ordering is corrected; that correction still awaits a native retry.
Screenshots were transcribed, manually checked and removed; concise evidence is
in `build/linkr/recording-hvn9mwcz/verified.json` (machine-local).

Remaining: move from startup diagnostics to persistent controller workers, root
port/device enumeration and retirement (stage 3), then signed HID input and
terminal integration (stages 4–7). Do not describe the diagnostic as usable USB.


Stage 2 validation: all six host helper suites pass ASan/UBSan, the kernel
instruction audit passes, and the startup diagnostic reaches BusyBox after real
command DMA/MSI on Intel and AMD remappers under BIOS and OVMF. These are
functional emulator results, not native qualification or performance evidence.
The next stage owns persistent workers, port resets and descriptor transfers.

Stage 3 transport increment: USB 2 port reset/recovery, Address Device,
EP0 packet-size evaluation, complete configuration validation, HID report
fetches, interrupt endpoint configuration and real eight-byte boot reports now
run in the explicit diagnostic. It submits another IN before Disable Slot and
requires proven command completion before reusing storage. A four-port USB 2 hub
fixture exercises hub class requests, child route strings and parent-before-child
lifetime. Both Intel/AMD and BIOS/OVMF profiles pass the hub probe; the direct
fixture additionally exercises a second root port. None of this starts a signed
input service or changes normal keyboard input yet.

Use `USB_TEST_HUB=1` with either `test-usb-xhci` target for the hub fixture. It
selects four ports deliberately: QEMU's current eight-port hub constructs a
short PortPwrCtrlMask bitmap; the checked parser refuses that malformed length.
The kernel does not relax descriptor bounds to accommodate this fixture bug.
Hub probing is bounded to 15 ports, five route tiers and 64 observed devices.
The current probe is synchronous and stops each device after inspection; active
hotplug, asynchronous service requests and generation-bound publication remain
stage 3 work. High-speed transaction-translator fields are constructed, but the
full-speed QEMU hub does not qualify physical TT behavior.

Stage 3 runtime increment: `USB_BOOT=1` keeps a BSP-owned controller worker
running. IRQ handlers only acknowledge and wake it; the worker drains reports
and checks root/hub attachment every 100 ms. Interface generations never wrap;
disconnect closes report handles before Disable Slot, and slot storage is reused
only after that command completes. The bounded copied report registry preserves
raw HID bytes and emits explicit loss/rescan notifications on overflow.

`test-usb-runtime` and `test-usb-runtime-uefi` exercise interrupt reports and
three detach/reattach generations, with `USB_TEST_HUB=1` for a four-port hub.
Intel/AMD BIOS and OVMF hub profiles pass; the direct Intel BIOS profile also
passes. These tests prove transport progress, not USB input into the shell.
Malformed descriptors, unsupported completion events and uncertain transfers
currently contain the whole controller and retain its backing; per-device error
recovery and service-facing class controls remain work for the next increment.
USB 3 devices, additional controller types and physical TT behavior are unqualified.

Native retry evidence is summarized in the machine-local
`build/linkr/recording-2izhtw36/verified.json`; all 109 distinct screenshots were
transcribed/hash-checked, key frames checked visually, and raw captures removed.

Stage 4 authority increment: a fifth authenticated role, input, has a single
controlled instance with UID/GID 4 and no MMIO/DMA/IRQ grants. USB_BOOT init starts
it after the terminal. Its nonblocking service API binds one process, enumerates
bounded immutable interface descriptions and consumes copied reports. Calls hold
the process image guard; exit/exec removes the binding. Failed event copyout
closes the consumer, requiring a fresh bind/inventory; bind discards prior queued
reports. No ordinary application or init can consume raw keys. Class output
requests and direct terminal IPC are not present in this increment.

Signing/policy sanitizer checks and Intel BIOS/AMD OVMF hub runtime tests pass.
The latter verifies actual signed-consumer reports and stale-generation refusal.
The new native probe receives an eight-byte Linkr keyboard report after selecting
configuration first, but subsequent diagnostic retirement stops. Additional
completion diagnostics are prepared; native retirement is not yet qualified.
All 112 screenshots from that run were verified/transcribed and deleted, with
concise results in `build/linkr/usb-ordering-capture/recording-xy72kzd4/verified.json`.

Stage 4 class output: the authenticated input role can submit only bounded HID
Output reports, with kernel-selected interface/endpoint addresses. The controller
uses a configured interrupt OUT endpoint when present, otherwise HID SET_REPORT;
there is no arbitrary USB setup-packet API. Sixteen copied request slots retain
running requests after consumer death, and generation-bound completion tickets
cannot be collected by another incarnation. Disconnect completes queued requests
without issuing hardware work. Uncertain hardware failure retains DMA backing
and contains the controller. QEMU keyboard LED output and service hotplug pass;
native LED output remains unqualified.

Stage 5 decoding foundation: the bounded userspace HID parser supports keyboard
arrays/bitmaps, report IDs, modifiers, rollover and LED output layouts. Long HID
items, delimiters and unsupported layouts are refused rather than guessed.
The shared US layout handles canonical control characters, cursor/editing keys,
locks and one bounded monotonic repeat timer. A pure PS/2 set-2 state decoder
produces the same keyboard snapshot model and suppresses hardware typematic.
Its initial normalized snapshot has six ordinary key slots plus modifiers.
Sanitizer tests cover malformed/truncated/mutated descriptors, bit offsets,
report IDs, modifier release, rollover, layout and repeat deadlines. Wiring the
consumer and both input transports to the private terminal link follows next.
