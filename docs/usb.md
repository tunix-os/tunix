# USB, keyboard input and mass storage

Tunix keeps xHCI, USB enumeration, DMA ownership and transfer retirement in the
kernel. A build-authenticated input service interprets HID reports, maintains a
US keyboard layout and repeat/lock state, and sends bytes directly to the signed
terminal service through a private shared ring. The terminal owns canonical/raw
processing, echo and signal generation; kernel foreground/process authority is
unchanged. Applications use their ordinary terminal descriptors, not raw keys.

Use [`devctl tree`](device-management.md) for controller, hub, port and
interface ancestry. `devctl monitor usb` includes unsupported devices.
`devctl monitor input` follows admitted input interfaces without exposing reports.

The input/terminal services also serve PS/2-only builds. `USB_BOOT=1` enables
the USB hardware transport. The virtual fixture and the native DMAR/IVRS
handoffs identify controllers by PCI class and revalidate their resource paths. The Q35
provider masks and disables MSI-X when present. The driver uses one MSI vector
after verifying that the competing interrupt mode is disabled.

Ordinary Q35 launches can use a delegated NIC alongside the kernel-owned
xHCI controller. The demo attaches QEMU's absolute USB HID tablet so GTK can
forward pointer coordinates without a grab or cursor warping on the host.
Use `make demo QEMU_USB_POINTER=usb-mouse` to exercise relative motion.
Set `USB_BOOT=0` to omit USB from an AHCI or NVMe demo, or
`QEMU_USB_MOUSE=0` to keep the controller without the emulated pointer.
The N100's reviewed Realtek NIC also runs alongside kernel-owned USB and NVMe.
See [native NIC support](rtl8169.md) and [hardware delegation](hardware-delegation.md).

The input service decodes standard HID relative and absolute motion, buttons,
the vertical wheel, and Consumer AC Pan in Mouse application collections.
It normalizes absolute axes from their descriptor's logical range. The
compositor maps those axes to the live output layout. It preserves an axis
when a report omits it. The service merges button state across devices and
sends events to the active graphical seat. Applications receive ordinary
Wayland pointer events. [HID report descriptors](https://docs.kernel.org/hid/hidintro.html),
[USB HID Usage Tables](https://usb.org/hid)

Linkr exposes relative and absolute Mouse interfaces alongside its keyboard.
Both pointer interfaces declare AC Pan with a 16-bit usage ID. They use the
same descriptor interpreter as other USB mice. On the N100, Linkr absolute
motion and click opened Appearance in Waybar. Relative motion and click
closed it, and the vertical wheel moved TVVT's scrollback.
[Terminal mouse behavior](tvvt.md)

The separate [hardware observation inventory](hardware-observation.md) copies device
metadata for `lsusb`, including hubs and devices without supported class drivers.
It covers managed xHCI transports and grants no access to input reports,
USB controls or transport handles. Observation IDs are distinct from report handles;
slot reuse gets a new ID and generation changes invalidate paginated queries.

## Boundaries and lifetime

Hard IRQ work acknowledges the controller and wakes its permanent scheduler-managed worker.
The worker owns command/control transfers, copies completed interrupt reports,
rearms IN transfers and checks root/hub attachment at 100-ms intervals. Each
enrolled controller receives its own boot-long state. The controller advertises
its slot count, scratchpad requirements and maximum event-segment count. The
primary interrupter uses two page-sized event segments when available and one
when the controller advertises only one. The consumer flips its cycle after
the last ERST entry. [Linux xHCI event ring setup](https://github.com/torvalds/linux/blob/v6.12/drivers/usb/host/xhci-mem.c#L2103-L2135)

Each occupied slot
receives storage for its selected interfaces. USB 2 hubs support up to 31 ports and five xHCI
route tiers. Endpoints at the final tier remain usable. A hub there stays unbound because its children cannot be addressed. Software retains port numbers above 15 even where a route nibble saturates; configuration
descriptors use the full USB 16-bit total length and retain all validated
alternate settings in heap storage sized from the descriptor stream.

Count distinct interface IDs during that walk so an incorrect bNumInterfaces cannot hide a sibling. Configuration and interface descriptors may extend their standard headers; advance by the validated wire length. Large
configurations share the controller's aligned bulk staging window. The input
service ABI carries HID report descriptors up to 16 KiB.

Directly attached SuperSpeed
Bulk-Only devices use USB 3 root ports. Hub and HID support use USB 2.
Linux v6.12 counts alternate settings per interface and allocates their storage
from the parsed counts, retaining up to 128 settings per interface.

Tunix checks uniqueness of each interface/alternate
pair using a bitmap per discovered interface. Class drivers use alternate zero when present and the first listed setting otherwise, following Linux USB core. Endpoint addresses must be unique across these initial settings. All 256 alternate
numbers fit, subject to the configuration’s 16-bit total length.
[Linux configuration parser](https://github.com/torvalds/linux/blob/v6.12/drivers/usb/core/config.c).

### HID registration and report ownership

Each HID publication receives an index from the live registry. After validating
a handle, the kernel directs output to the controller recorded at publication.
Controller and slot numbering consume no public handle space.

Each pending
LED request owns a ticket until collection. Requests queue in FIFO order per
controller, and the worker rechecks the interface generation before transfer.
The per-interface budgets use Linux usbhid’s FIFO sizes of 64 for interrupt OUT
and 256 for control requests. Disconnect lets the service collect the outcome
even after it has discarded its keyboard state.
[Linux HID definitions](https://github.com/torvalds/linux/blob/v6.12/include/linux/hid.h).

The input service allocates keyboard and mouse fields as it discovers
them on each interface. The parser follows Linux's 16 KiB report-size bound
and uses full-width field offsets. Raw input events keep small payloads inline
and allocate larger reports at their exact size.

The signed service retries a short buffer with the
required size before the kernel advances the queue. Allocation pressure emits
an ordered loss event so keys cannot remain stuck. The older inline ABI retains
its original size. Buffered output allocates the command together with its data
and keeps the copy through hardware completion.

xHCI sizes its DMA buffers from the largest input and output reports declared by
the HID descriptor. The endpoint descriptor still governs wire packet size and
service interval. Per-slot IOVA reserves aligned ranges for reports up to 16 KiB,
while physical pages are mapped for actual transfer buffers. Control SET_REPORT
can use the controller's serialized large staging area.

### Disconnect and DMA retirement

Disable Slot and IOMMU
invalidation precede DMA backing retirement. This follows the sizing policy of
[Linux usbhid](https://github.com/torvalds/linux/blob/v6.12/drivers/hid/usbhid/hid-core.c).
Interface identifiers carry monotonic generations.

Disconnect closes publication
before Disable Slot, and only successful command completion permits slot/buffer
reuse. Unknown completions, malformed devices and uncertain hardware completion
currently contain the whole controller, retaining DMA backing and IOMMU mappings.
BOT can clear a stalled bulk endpoint when the command's status remains
recoverable. Unknown transfer ownership triggers containment.

A confirmed root-port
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

### Input service authority and delivery

The input role (ID 5, UID/GID 4) has one controlled instance and no controller
register, DMA or IRQ grants. Its process-bound API supplies immutable descriptor
snapshots, a shared FIFO for input events and independently tracked output tickets.
Each live interface contributes 64 events of backlog, the Linux hidraw ring
size. The FIFO acquires backing in blocks as traffic arrives and releases
drained blocks outside the registry lock, retaining one spare for reuse.

Overflow explicitly requires key-state reset and inventory rescan.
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

## Mass storage

`USB_BOOT=1` probes the default alternate of SCSI transparent Bulk-Only
interfaces on managed xHCI controllers. The driver queries GET_MAX_LUN on each matching interface, scans its logical units, reads
capacity and enables writes when it can check write protection and complete
SYNCHRONIZE CACHE. It registers power-of-two logical sectors from 512 through 4096 bytes with the
common disk layer.

Partition parsing, scoped raw storage, mount and writeback
all use their normal block interfaces. Each interface owns its bulk rings and command tags. The worker rotates among
slots, interfaces and logical units with pending requests. UAS and SuperSpeed hubs
are outside the current transport profile.

The migratable controller owner drives command wrapper, data and status stages.
It parks on xHCI completion IRQs, checks status signatures/tags/residue and
processes unrelated HID completions while waiting. One controller-local DMA
buffer accepts up to 240 512-byte sectors per BOT command, following Linux
usb-storage. The worker splits the data phase at xHCI’s 64-KiB buffer boundaries
and stops on a short IN transfer before reading command status.

Request staging stays in CPU-owned memory. The shared
block ledger grows on ordinary request pressure while both prepaid writeback
slots keep their identities. Moving the ledger preserves FIFO order and active
tickets. Disconnect releases overflow storage after the last ticket retires. Disk selection
rotates between occupied slots and port topology polls run on their own cadence.

### Storage disconnect and reattachment

| State at disconnect | Driver action |
| --- | --- |
| Request has not reached the controller | Close admission and cancel unpublished work. |
| Command was published | Report uncertainty if its outcome is unknown. Never replay the command. Wait for Disable Slot before reusing rings or DMA backing. |
| Completion identity is unknown | Contain the controller and retain its DMA backing. |
| A disk returns | Register a fresh identity. Old entries report offline, and mounts and data stay tied to the original disk. New volume lookups skip offline entries. The inventory grows on demand and retains old ordinals for this boot. |

### Boot and storage qualification

`make run-uefi ROOT_DISK=1 ROOT_TRANSPORT=usb` attaches a USB root under the
reviewed Q35 xHCI profile. `UEFI_ROOT_SOURCE=PARTUUID=<uuid>` passes an explicit
GPT root selection through GRUB.

For removable boot validation, run
`make -j32 test-usb-storage-uefi IOMMU_TEST_VENDOR=amd` with `intel` to
exercise VT-d emulation, or with `USB_TEST_HIGH_SPEED=1` to force USB 2.
Both fixtures verify a 64 MiB ext2 file across clean reboot with Linux e2fsck
and SHA-256. The high-speed fixture loads GRUB from LUN 0 and mounts a writable
GPT root on LUN 1. Set `USB_TEST_ROOT_SECTOR` to exercise 512-, 1024-, 2048-
or 4096-byte logical sectors on that root.

The SuperSpeed fixture boots a
single GPT stick and exercises unplug during a throttled read with a live USB
keyboard, then mounts the reattached disk under a fresh identity.
`USB_TEST_PEER_SECTOR` selects the read-only peer’s sector size (default 4096).
The fixture records cold-read and buffered-copy timing and QEMU backing I/O
counts in `result.json`.

Set `USB_TEST_VCPU_PINS` and `USB_TEST_HELPER_CPUS` to
record verified placement. Physical AMD xHCI requires a reviewed platform handoff.

## Keyboard behavior

The HID parser accepts bounded keyboard arrays/bitmaps, report IDs, modifiers,
rollover and LED output layouts. It rejects unsupported long items, delimiters
and layouts rather than guessing. Non-keyboard HID interfaces remain unexposed
to applications. Only report IDs with keyboard fields allocate key snapshots. Variable fields
can repeat a usage up to the report’s bit length. Array selectors outside the
declared usage set are rejected. Multiple keyboard states are merged before
applying modifiers.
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

| Target | Coverage |
| --- | --- |
| `make test` | Descriptor, ring, context, report-generation, output-lifetime, HID, layout and PS/2 state sanitizer tests. |
| `test-usb-runtime`, `test-usb-runtime-uefi` | Signed-consumer delivery, stale handles, retirement, re-enrollment and three unplug/replug cycles. `USB_TEST_HUB=1` adds a four-port hub. `USB_TEST_PS2=1` checks that PS/2 can execute a command through the same service after USB keyboard removal. |
| `test-usb-keyboard`, `test-usb-keyboard-uefi` | Canonical editing, raw reads, signals, EOF, display and direct-read lifetime with PS/2 absent. |
| `test-usb-shell`, `test-usb-shell-uefi` | BusyBox editing and commands, Ctrl-Z, foreground resume, Ctrl-C and clean shell exit with PS/2 absent. |

Run the VM targets sequentially with `IOMMU_TEST_VENDOR=intel` and `amd`.
Find evidence under `BUILD_DIR/usb-runtime/results` or `BUILD_DIR/usb-input-results`.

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
