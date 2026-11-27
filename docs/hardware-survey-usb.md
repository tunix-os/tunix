# Hardware survey USB

`make -j32 hardware-survey-usb` builds
`build/hardware-survey/images/tunix-survey.img`. The output is a regular
file with a GPT, FAT32 EFI System Partition, and an ext2 results partition.
Each fresh build assigns a unique results `PARTUUID`. The builder uses a
matching host Linux kernel and module tree by default. Set
`SURVEY_LINUX_KERNEL=/path/to/bzImage` to choose another installed kernel.
Its matching modules must be available under `/lib/modules`.

The Linux entry expects x86-64 UEFI, devtmpfs, GPT, Linux's ext4 driver with
ext2 support, and USB mass storage drivers. The build uses a static Linux
BusyBox, pciutils, blkid, cpio, GRUB EFI tools, dosfstools, mtools, e2fsprogs
and sgdisk. The kernel version comes from the Linux x86 boot header.
[Linux boot protocol](https://docs.kernel.org/arch/x86/boot.html) ·
[Linux initramfs](https://docs.kernel.org/filesystems/ramfs-rootfs-initramfs.html)

Write the image to a dedicated USB stick and select that stick in the
firmware's one-time UEFI boot menu. The removable GRUB loader is unsigned,
so use the board's non-Secure-Boot path. Run **Linux hardware survey** first.
Then power the machine back on with the same firmware settings and select
**Tunix native survey**. Save the reports from partition 2 under `/surveys`.
Avoid booting with two copies of the same image attached because they share
the same partition UUID.

- **Linux** runs from initramfs. It resolves the exact results `PARTUUID`
  and checks the marker under a read-only mount before remounting writable.
  The bundle includes raw ACPI table bytes from Linux sysfs, including
  dynamic tables when exposed, plus PCI capabilities and topology, IOMMU
  groups and reservations, DMI board/firmware identifiers, CPU/cache
  topology, the memory map and the boot log. The PCI and IOMMU evidence
  reflects the running Linux kernel's setup.
- **Tunix** shows numbered boot checkpoints and the fatal band using the
  framebuffer. It records the bounded early console transcript, native
  hardware queries, the kernel log and qualified CPL3 wait flags. The
  transcript shows ECAM windows, copied IVRS records, strict endpoint-scope
  resolution and actual DMA/IRQ remapping status. The signed survey init
  checks the same marker through the unmounted partition before fsck.
  It writes only after the normal xHCI and ext2 paths admit the results
  device. The approved virtual handoff qualifies storage in QEMU. Physical
  Ryzen xHCI handoff still requires board qualification, so capture the
  last screen checkpoint if the native entry cannot save. Linux can
  collect the baseline independently on those systems.

Both successful collectors produce a fresh directory with a manifest,
`SHA256SUMS`, and a final `COMPLETE` marker, then cleanly power off.
The manifest identifies optional probes that returned partial data.
Verify the files from each report directory with `sha256sum -c SHA256SUMS`.

For an installed Linux baseline collected without rebooting, create an output
directory and run `sudo sh tools/survey_linux_collect.sh OUTPUT_DIRECTORY`.
It reads the running kernel's tables and device topology. The report
directories are owned by root with private permissions.

## Validation

`make -j32 test-hardware-survey-usb` boots both entries in separate KVM/OVMF
guests against the same copy of the image. For the test, choose a Linux
kernel with a built-in 8250 serial console. The fixture checks raw ACPI
tables, native inventory and the sealed boot transcript, then verifies
ext2 consistency and both reports' checksums using Linux tooling. It also
checks for zero disk changes when Tunix refuses IOMMU handoff and when either
entry finds a missing results marker. The built image remains ready for a
fresh run.

## Ryzen 9950X on B650I AORUS ULTRA (F34)

The first physical test on 2026-11-26 produced a complete Linux report with
kernel 7.0.0-44-generic. The APIC, IVRS, MCFG, FACP and DSDT tables matched
the installed-Linux baseline byte for byte. Linux brought up 32 CPUs in
xAPIC mode and enabled AMD-Vi interrupt remapping. Its I/O APICs were ID 32
at `0xfec00000`, GSI 0–23, and ID 33 at `0xfec01000`, GSI 24–55. The MADT
and installed Linux's BSP APIC-base MSR agreed on `0xfee00000`.

Tunix displayed a 1920×1080 GOP console and parsed the XSDT, including
32 CPUs, two I/O APICs, two interrupt overrides and one NMI entry. It stopped
at checkpoint `09 APIC and IRQ routing` with `apic: initialization/self-IPI
failed`. That image had self-tests disabled. The failure occurred before
Tunix's PCI and IOMMU setup, so USB storage admission had yet to run.

The next survey image distinguishes LAPIC preparation, BSP LAPIC
initialization and I/O APIC initialization. MMIO refusals print the
address, RAM-alias state and classified firmware cache policy. Linux
reported EFI MMIO descriptors covering the APIC apertures. The first
photo does not establish whether mapping, local setup or I/O APIC register
validation rejected the hardware.

The stick enumerated under AMD xHCI `0000:0d:00.0` (`1022:43f7`) at
SuperSpeed in Linux. Linux placed that controller and upstream bridge
`0000:03:0c.0` together in group 23 and used MSI-X. This is the port path
to check during future whole-group xHCI handoff work.

With x2APIC forced in firmware, Linux booted after adding `intremap=off`.
The installed kernel already used `CONFIG_IOMMU_DEFAULT_PASSTHROUGH=y`, so
`iommu=pt` repeated its default DMA policy. Firmware entered x2APIC and
supplied x2APIC MADT records. Linux disabled x2APIC after bypassing interrupt
remapping, then brought up all 32 CPUs in xAPIC mode. The NVMe controller at
`0000:0f:00.0` initialized and received MSI-X interrupts. MADT, IVRS and DSDT
differed from the Auto-mode capture. The workaround implicates the
interrupt-remapping and x2APIC path, with the failing operation still unknown.

On the same F34 board and Linux 7.3.6-jbox3-xanmod1, replacing
`intremap=off` with `x2apic_phys` kept physical x2APIC and AMD-Vi interrupt
remapping active together. All 32 CPUs came online. The BSP APIC-base MSR
read `0xfee00d00` and the FADT flags were `0x0003c5a5` (bit 19 clear).
All 33 NVMe MSI-X vectors (admin plus 32 I/O queues) had delivered remapped
interrupts. A 16 MiB direct read completed from the root disk and the vector
counts advanced. Physical destination routing is the verified Linux reference
for this board. The precise cause of the reported clustered-mode hang is open.

The second physical Tunix run, with x2APIC available, passed BSP local APIC
initialization. At checkpoint 09 it reported an I/O APIC mapping refusal at
`0xfec00000` with `RAM-alias=0 firmware-policy=1 firmware-WB=1`. The
Linux EFI runtime map identifies the containing descriptor as type 11 (MMIO),
base `0xf7000000`, length `0x7e00` pages, attributes `0x800000000000100d`.
It offers both UC and WB. Tunix now prefers UC for such MMIO descriptors,
including for firmware accesses to the same pages. The memory-policy regression
covers both board I/O APIC pages. The third physical run passed checkpoint 09
and reached checkpoint 14 (SMP startup). CPU 7 (APIC ID 14) came online and
CPU 8 printed its XSAVE configuration before the BSP timed out. The exact AP
operation and cause are unresolved. The survey now names the target CPU, firmware
APIC ID and last entered startup stage in the fatal band. Its GOP console uses
the full framebuffer with five rows reserved for fatal output (240 columns and
62 ordinary rows at 1920×1080).

The fourth physical run reported `CPU=8 APIC-ID=16 stage=clock calibration`.
Linux places this ID in the second L3 domain. CPUs 0–7 had accepted their
local TSC measurements; CPU 8 passed local APIC initialization before the
timeout. HPET was the active reference at 14,318,180 Hz. The next survey
uses the BSP's qualified local TSC to time its one-second wait for each AP,
avoiding continuous BSP reads of the reference counter during AP calibration.
The AP still measures against the hardware reference. Without a qualified
BSP TSC the watchdog retains the reference-clock path. A timeout now names
the calibration substage. Reference contention remains a hypothesis until
tested on the physical board.

The fifth physical run brought all 32 CPUs online and reached checkpoint 17.
Namespace load failed when the interpreter first accessed `\_SB.SMIC`.
The F34 DSDT declares 8 MiB at 0xfed80000, but reads a single byte at
0xfed8036a to construct the SSMI port region. Mapping the whole declaration
exceeded Tunix's register mapping limit. The later missing GPIO object followed
the aborted DSDT load. The sparse-field adapter described in
[device protection](device-protection.md) now handles this case. The FCFG
declaration (16 MiB) can use the same path for accesses inside MCFG.

### Replaying a Linux survey before another hardware boot

The Linux report's `acpi/` directory contains the binary firmware tables. On
the F34 board, copy the DSDT and SSDT1 through SSDT13 to a writable work
directory and retain their load order. For example, from Bash with ACPICA tools
installed and `report` set to the Linux report directory:

```bash
cp "$report/acpi/DSDT" "$report/acpi"/SSDT{1..13} .
tables=(DSDT SSDT{1..13})
iasl -da "${tables[@]}"
acpiexec -vr -b 'find SMIC;find GPIO;find PCI0' "${tables[@]}" >acpiexec.log 2>&1
```

Use verbose region traces to identify accessed addresses, widths and firmware
objects. On this capture the simulated interpreter loaded 14 tables, found GPIO
and PCI0, and executed 15 _INI methods with six _STA evaluations. Register
contents are simulated and can select different AML branches from hardware.
Compare any suspect access with the Linux resource map, MCFG, MADT and IVRS,
then exercise the corresponding Tunix checks with `test-acpi-memory-region`
and `test-acpi-hardware-uefi`. The latter makes real accesses to an emulated
PCI test device through a large AML region. Use the minimum physical boots
needed to verify firmware register values, interrupt delivery and device handoff.

### F34 preflight for interrupt and USB ownership

Replaying the live IVRS with Tunix's `read_io_table` accepts two IVHD
descriptions (0x10 and 0x11) of one unit at 0000:00:00.2, MMIO 0xf7600000.
The MADT and IVRS identify two distinct interrupt requesters:

| I/O APIC | GSI | IVRS requester | Device setting | Tunix `resolve_ioapic` |
| --- | --- | --- | --- | --- |
| 32 | 0–23 | 00:14.0 | 0xd7 | unsupported |
| 33 | 24–55 | 00:00.1 | 0x00 | resolved |

HPET handle 0 also names 00:14.0. Review the per-requester special-transaction
policy before programming that shared DTE. Linux records special-device mappings
and applies the corresponding IVHD flags in
[the AMD IOMMU initializer](https://github.com/torvalds/linux/blob/master/drivers/iommu/amd/init.c).
The AMD remapper now selects a separate interrupt table by controller/requester.
Quiescence and directed EOI checks cover every controller and pin. Both F34
controllers report version 0x21. The strict activation path still refuses the
0xd7 settings until a physical provider accounts for special traffic on 00:14.0.

The USB stick's controller at 0d:00.0 has a 32 KiB BAR0 at 0xf6b00000, MSI
and eight MSI-X entries. Linux assigns eight vectors and exposes only a bus
reset in reset_method. The chipset endpoint shares group 23 with 03:0c.0.
The kernel xHCI driver can retain a provider-owned, page-aligned power-of-two
BAR of this size and checks its operational, runtime and doorbell ranges
against the supplied extent. It can select one MSI vector after firmware MSI-X
has been disabled. The survey's Q35 test boots and saves reports with both
capabilities advertised. Physical AMD scope inspection retains the strict
IVRS reservation gates. The Linux [USB PCI handoff](https://github.com/torvalds/linux/blob/master/drivers/usb/host/pci-quirks.c)
is a reference for the firmware ownership exchange.

For the next F34 boot the survey samples AMD-Vi control and the device table
register, the USB command/status and accessible legacy ownership/SMI controls
before namespace load. It matches ECAM identity, decode registers and the IVHD
before reading MMIO. A compact F34 line reappears in the fatal band or at root
admission refusal. All-ones placeholders indicate unavailable samples. Once
discovery succeeds, the report also lists PCI functions with bus mastering
enabled. Capture the final screen when ext2 is unavailable.

The physical activation provider remains outstanding. The first ordinary
requester in F34's IVHD is 00:00.3; the host bridge and IOMMU function are
outside that range. Whole-platform handoff must account for them, the HPET and
SMBus sharing 00:14.0, live firmware DMA, and the display. Linux's runtime
state cannot establish which engines GRUB left running.

The sixth physical run loaded all 14 AML blocks and completed namespace
initialization. It stopped during interrupt-model selection. F34's `_PIC(1)`
calls `\_SB.DSPI`, which samples the byte-wide i8042 status register at port
0x64 twice between chipset routing writes. Tunix denied the first read.
The SystemIO adapter now permits that exact read. Port 0x60 still belongs to
the keyboard data path and writes to 0x64 still belong to the command path.
Replaying the board tables with `acpiexec -vr -b 'evaluate \_PIC 1;evaluate \PICM'`
in the offline procedure above completes the method and leaves PICM equal to 1
with simulated registers. With that model selected, the board's PCI0 _OSC
returns the original 12-byte query-only buffer. The 240-byte PCI0 _CRS returned
by the interpreter also passes Tunix's uACPI descriptor conversion and root
resource checks: ten windows and bus numbers 0–255.

The same photo shows a stable programmed AMD-Vi device-table register, with
the IOMMU enable bit clear in a nonzero control register. The xHCI PCI command
was 0x6 (memory decode and bus mastering enabled), USBCMD 0x8 and USBSTS 0x11
(run bit clear, halted bit set). USBLEGSUP was 0x801 with both ownership
semaphores clear, and USBLEGCTLSTS was zero. These observations narrow the
handoff review; the other DMA-capable functions and shared interrupt requester
still require accounting.

The seventh physical boot completed PCI enumeration through ECAM (one root,
47 functions). Both IVHD records decoded, and the survey resolved the USB
controller at 0d:00.0 to AMD-Vi unit 2 with DMA source 0x0d00. Tunix reported
DMA and interrupt remapping inactive. The kernel completed interrupt and
thread bring-up, verified the init image, activated its role and started PID 1.
The screen remained at the kernel's `userspace: init PID=1 ring 3 ready`.
That build sent survey PID 1's console writes only to COM1. In particular,
if USB root admission failed, PID 1 printed the reason there and parked
indefinitely. The physical run cannot distinguish that path from an earlier
stall. Survey builds now mirror bootstrap console writes to the framebuffer.
The QEMU refusal test reads the stop message back from the framebuffer pixels.
PS/2 initialization also reported failure. The operator observed no visible
response to USB keystrokes. This survey init starts no input service and
reads no keystrokes; qualify USB input separately after physical xHCI handoff.

### F34 endpoint handoff trial

The native survey entry now attempts firmware retirement of 0d:00.0 on
the captured x2APIC IVRS profile. It runs in a BSP worker with AML delivery
paused. Admission rechecks the PCI identity, upstream route, power state,
MSI-X layout, resource claims and the AMD-Vi control/status registers.
A halted xHC with both firmware semaphores clear and SMIs disabled can
transfer ownership without a bridge reset. Tunix sets the OS semaphore,
masks endpoint interrupt sources, clears bus mastering and waits for PCIe
Transactions Pending to clear. A failure after changing hardware stops the
boot. A preflight refusal prints the gate on the survey screen.

Replaying Tunix enumeration and catalog construction against the running
Linux host found all 47 functions in one conservative Tunix group. The
captured PCI0 resource windows and live bridge decoders admit the 32-KiB
USB BAR in a resource-plan replay before boot-specific exclusions. Linux
group 23 is useful topology evidence; Tunix retains its own grouping.
Dormant endpoint retirement confers no group delegation or DMA authority.

The final screen reports firmware retirement and read-only observations of
the other three xHCs, NVMe, GOP and the shared HPET/I/O APIC requester. Record
that screen for the whole-unit provider. This stage leaves the AMD-Vi engine
and upstream forwarding untouched. USB enumeration, report writes and USB
keyboard input on this board still depend on protected controller startup.

The eighth physical boot reached survey init and displayed the root admission
failure. Endpoint retirement stopped at the AMD-Vi idle check, before the first
xHCI write. Control was `0x220000000400` and status was zero. Bit 41 is
BlkStopMrkEn, a reset-enabled stop-marker filter on supporting hardware.
The idle check now accepts the photographed control word with status zero.
BlkStopMrkEn and EPHEn each require their matching extended feature bit. See MMIO offset 0018h in the
[AMD IOMMU specification](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/specifications/48882_IOMMU.pdf).

The three other xHCs (10:00.3, 10:00.4 and 11:00.0) showed USBCMD 8 and
USBSTS 1. The internal NVMe controller was enabled and ready (CC.EN and
CSTS.RDY set). The Radeon GOP occupied 8,294,400 bytes starting at BAR0,
0xfce0000000. HPET 0 and I/O APIC 32 reported the same requester 0x00a0,
with firmware flags 0 and 0xd7 respectively. These are pre-handoff readings.

The bundled F34 survey runs the boot controller retirement, driver capability
and supported-protocol checks, and a connected-root-port snapshot in one boot.
After boot controller retirement succeeds, it attempts the three on-die xHCs
in turn. Each requires its own PCI route, full BAR claim, dormant controller,
firmware-released legacy semaphore, IRQ masking, bus-master disable and
transaction drain. Peers on the same multifunction device keep their own
configuration and the parent bridge stays untouched. A pre-write refusal on
one peer allows the others to be checked. Uncertain retirement after a write
stops the machine. The final screen lists PCI bus-master state for outstanding
non-bridge endpoints even after an initial preflight refusal. This inventory
does not prove quiescence of the display, NVMe, or non-PCI platform sources.

The ninth boot passed the AMD-Vi stable-idle check (control
`0x220000000400`, status zero). It reached the combined ECAM/configuration/BAR
claim refusal before mutating the chipset xHC. Linux's initial PCI scan and
its live resource tree both place `0d:00.0` BAR0 at `f6b00000–f6b07fff`
under bridge `03:0c.0`. A host replay with all 47 functions, five captured
system-resource templates and Linux RAM/ACPI extents admitted all four xHC
BARs. Linux has already initialized these devices, so this replay cannot
identify the failing firmware-time claim.

The survey distinguishes an incomplete resource tree (including a failing
bridge's requester and decoder registers), ECAM selection, configuration
ownership, BAR ownership and BAR routing. PCI conservatively reserves the
possible low-address range of ambiguous all-zero optional bridge decoders.
Linux distinguishes unimplemented decoders by probing register writability.
See [Linux PCI bridge probing](https://github.com/torvalds/linux/blob/v6.12/drivers/pci/probe.c).
Neither the replay nor the bridge regression establishes that an all-zero
decoder caused the photographed refusal.

### Planned Tunix routing and TLB shootdown work

1. Qualify physical routing on the board first. Record the active local APIC
   mode on each CPU, the destination mode and AMD-Vi interrupt-remapping state.
   Verify delivery with a remapped device interrupt on its intended CPU.
   Exercise both the firmware configuration that yields xAPIC and forced
   x2APIC with physical destinations. Diagnose the earlier checkpoint 09
   failure independently.
2. Add an all-excluding-self IPI fast path for TLB shootdowns in both modes.
   Use one send only when the target mask exactly matches every other hardware
   recipient and all are ready to handle the vector. Keep physical unicasts
   during partial CPU bring-up and for subset masks. Publish the request before
   sending and wait for every target to acknowledge its local invalidation.
3. Compare the two paths on the 32-thread system. Check single-target, sparse
   and all-peer masks for correct invalidation and acknowledgments. Measure
   sends per shootdown and time to the final acknowledgment. Consider legacy
   xAPIC logical clusters (four selectable CPUs per cluster) only if subset
   shootdowns frequently share a cluster and measurements justify the setup.
   Keep device interrupts physically addressed during any such IPI experiment.
