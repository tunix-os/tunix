# Physical preflight UEFI profile

`make -j2 diagnostic-uefi` builds a self-contained image for early physical
bring-up. It uses the ordinary GRUB/Multiboot2 entry, hardware admission,
ACPI runtime and PCI discovery. It does not install a boot entry or modify a
host partition. `DIAGNOSTIC_BUILD_DIR` overrides the default `build/diagnostic`.

| Artifact under that directory | Purpose |
| --- | --- |
| `kernel/tunix.elf` | Kernel plus embedded root and signed diagnostic init; existing GRUB can load this directly |
| `images/tunix-diagnostic.efi` | Standalone x86-64 GRUB with the same kernel embedded; existing UEFI GRUB can chainload it |
| `images/tunix-uefi.img` | FAT32 ESP image for OVMF or a separately provisioned boot medium |

The target fixes `DIAGNOSTIC_BOOT=1`, `LOG_LEVEL=3`, full ACPI initialization,
`PCI_DISCOVERY=auto` and `IOMMU_BOOT=1`. It disables ordinary self-tests,
benchmarks, laboratory profiles, BAR allocation, AHCI and disk-root startup.
The profile rejects fault-injection and incompatible configurations. CPU feature
admission is unchanged; build flags never grant a physical handoff provider.
Other embedded service images remain available to the kernel's normal trust
validation, but diagnostic init does not launch them.

Diagnostic PID 1 checks its authenticated role, the embedded root and console,
then checks monotonic-clock progress across a one-second timer sleep. It prints
an explicit completion marker and remains alive, sleeping without further
output. It needs no terminal service, shell or keyboard. Interrupt and firmware
workers remain active; this is not a hardware halt. Failures print the failing
check and exit PID 1, causing the kernel's fatal-init handling.

The first two stages of the screenshot-based workflow are implemented. Existing
boot logs report firmware/framebuffer, CPU/clock, ACPI and PCI/IOMMU progress.
Numbered transcript replay is also implemented. A compact hardware overview precedes each cycle; the Linkr recorder remains
follow-up work. The N100/Linkr setup has no usable serial debug
channel: physical evidence must come from the screen.

## Boot evidence and fatal output

The diagnostic standalone GRUB payload embeds its own font and displays a
two-second handoff notice before entering the kernel. Kernel checkpoints identify
the operation about to run, from descriptor/memory initialization through clocks,
SMP, ACPI, PCI, IOMMU admission and userspace startup. The transcript begins with
a Git build label and compilation time. These are diagnostic labels, not an
authenticated source manifest; retain the actual image hash with captures.

A boot-owned 64-KiB circular transcript captures plain kernel and terminal text,
including messages emitted before the display exists. Capture allocates nothing,
uses no GS/clock state and never waits on an interrupted writer. It keeps at most
4,096 bytes per write. Window metadata reports overwritten bytes, dropped spans
on contention, and writes reaching that limit; the last category includes a
string ending exactly at the limit. Reads copy at most 512 bytes and explicitly
report busy or overwritten data. The buffer is not a persistent log. Ten seconds after init launch, a dedicated
ordinary kernel thread copies a fixed snapshot and replays sixteen body rows per page, with
three-second dwell times and repeating numbered cycles. Header counters identify
overwritten, contended and limited writes; a failed snapshot copy is labeled
PARTIAL. Later events remain in the live ring but are not added to this snapshot.
Replay writes directly to the display without recapturing itself, sleeps outside
all log/display locks, and yields to the reserved fatal band.

After permanent paging maps GOP, the diagnostic profile initializes the display
before expanding the allocator to all RAM, then replays up to 4 KiB of early
messages. No kernel drawing is possible before that mapping succeeds; a failure
there can only be localized to the last captured GRUB notice. Firmware/video mode
changes may temporarily blank the display. Optional COM1 mirroring has bounded
polling and retires the sink after a timeout, so it cannot hold up this profile.

Ordinary diagnostic output uses the top 20 rows. The bottom five rows are reserved
for the first fatal owner, which writes directly without the ordinary renderer's
lock, cursor or cell buffer. Other CPUs and interrupted normal writers cannot
overwrite that band. The fatal record retains the current phase and bounded
message separately from the transcript; fatal exceptions include vector, error,
RIP and CR2 there. Subsequent ordinary display writes are suppressed. This does
not stop other CPUs or recover damaged paging/framebuffer hardware. Normal builds
retain their 25-row console and do not link the diagnostic transcript/workload.

## One-time GRUB deployment

The selected deployment approach is an additional one-time entry in the N100's
existing Linux GRUB, loading a payload from either the FAT32 ESP or the ext2
partition labeled `TUNIX`. The ordinary Linux default must remain intact.
GRUB reads the payload into memory; Tunix does not need an NVMe or filesystem
driver to continue this boot.

Before deployment, inspect the remote system's actual GRUB configuration,
filesystem UUIDs, Secure Boot state and available space. Confirm the label is
unique and identify the intended partition before copying. Do not write the
whole `.img` onto an existing partition, replace `EFI/BOOT/BOOTX64.EFI`, or change
the default OS. A suitable separate payload location is
`/tunix/diagnostic/tunix.elf` on the selected filesystem.

For the ext2 option, the proposed entry is:

```grub
menuentry 'Tunix diagnostic (one-time)' --id tunix-diagnostic {
    insmod part_gpt
    insmod ext2
    search --no-floppy --label TUNIX --set=tunix_root
    insmod all_video
    set gfxpayload=800x600x32,auto
    multiboot2 ($tunix_root)/tunix/diagnostic/tunix.elf
    boot
}
```

Use `insmod fat` and a verified filesystem UUID instead for the ESP. The
standalone `.efi` is an alternative chainload payload, not a prerequisite for
direct Multiboot2 loading. Prefer it when deploying the handoff notice: use
`chainloader ($tunix_root)/tunix/diagnostic/tunix-diagnostic.efi` instead of the
`multiboot2` command. Its notice/font configuration is embedded; the minimal
direct-ELF entry above does not supply it. Verify GRUB supports the selected path
and its writable environment supports one-time selection before using
`grub-reboot tunix-diagnostic`. No deployment or reboot is performed by either
Make target. A one-time selection does not reset a hung machine; recovery must
be arranged before the first physical boot.

## Validation and hardware boundaries

`make -j2 test-diagnostic-uefi` builds this profile and boots it under OVMF/KVM
with two vCPUs, 5 GiB RAM and HPET disabled. It requires RGB framebuffer boot,
embedded-root/console readiness, timer sleep and the diagnostic completion
marker. It deliberately provides no virtual IOMMU takeover assertion. The
normal admission/refusal logic stays enabled. Host wait-feature selection
follows the existing QEMU profile; it never forces absent Intel features on AMD.

Run `make -j2 test-diagnostic-screen` for framebuffer-only qualification, with
QEMU's serial device removed. The runner decodes actual rendered pixels, requires
the completion message to remain stable for two seconds, and retains PNGs, decoded
text, image hashes and command/result JSON in distinct `screen-results/run-*`
directories. Transient firmware modes are captured without interpreting them as
kernel text. `test-diagnostic-fatal-screen` additionally injects a real NMI after
completion and requires the reserved fatal band to show vector 2 stably. Run VM
targets sequentially. `test-diagnostic-log` runs ASan/UBSan wraparound, stale-read,
contention and first-fatal retention checks against the production implementation.

Screenshot tests run on the current development host. AMD MWAITX coverage does
not qualify N100 WAITPKG; native N100 execution remains a separate requirement.

This is functional emulator coverage, not N100 hardware qualification. The
[N100 survey](n100-hardware.md) describes the required physical checks and
remaining drivers. Full ACPI executes firmware methods; this is not a promise
of read-only hardware operation. Physical DMA protection remains unqualified.
The existing [NVMe logging plan](diagnostic-uefi-plan.md) is a separate extension;
this screenshot-first profile performs no diagnostic disk writes.

Validation on the AMD 9950X development host (2026-10-30) reached diagnostic
completion under OVMF/KVM and the ordinary init/keytest prompt in a separate
regression build. A framebuffer capture verified readable CRLF diagnostic
output without the terminal service. The retained standalone EFI loader matches
the ESP copy; GRUB entry syntax, EFI architecture and incompatible-profile/output
refusals passed. Evidence is under `build/diagnostic`, including
`validation-final-retry.log`, `normal-init-regression.log`,
`artifact-checks.json` and `inspect-final/screen.png`.

Two Step 1 VM attempts timed out before kernel serial output; subsequent boots
of the unchanged images completed. Their cause has not been established or fixed.
Retain `validation.log` and `validation-final.log` alongside the passing evidence;
the new checkpoints and framebuffer-only runner provide evidence for future
occurrences. Step 2 also exposed and fixed a different issue: simultaneous NMI
reporters could freeze ordinary output while the fatal renderer was busy. The
reserved status band passed that case. Step 2 evidence is under
`build/diagnostic-stage2` and `build/diagnostic/screen-results`.
No physical deployment or boot has been validated yet.

## Hardware overview

Each replay cycle starts with a five-second overview built from published boot
data: firmware type, CPU vendor/count, BSP CET and PCID state, INVPCID, advertised
WAITPKG/MWAITX, common-TSC qualification/frequency, RAM address ceiling, framebuffer
geometry/address, ACPI root/IOAPICs, ECAM windows, DMAR/IVRS presence, PCI discovery
state/counts and actual DMA/IRQ remapping activation. This is a fixed snapshot,
not a live monitor. CPU feature advertisement is explicitly distinct from CPL3
wait-helper qualification; physical ownership is still unqualified. No new
configuration reads/writes or AML evaluation are performed for presentation.
Detailed firmware/device records remain available in the transcript pages.

`make -j2 test-diagnostic-overview` requires the second overview cycle using
framebuffer pixels with no serial device. The AMD-host run retained all first-cycle
transcript pages and verified the advertised wait features and inactive remapping
labels; evidence is in `build/diagnostic/overview-results`. The diagnostic GPR
instruction audit passed. Native N100/WAITPKG execution remains pending.

## Linkr recorder

`python3 tools/linkr_record.py --seconds 900 --fps 5 --max-mib 256
--image build/diagnostic/images/tunix-diagnostic.efi` records the remote screen
using `Linkr_IP` and `Linkr_TOKEN` from the environment. Put the command on one
line. Each invocation creates a distinct `build/linkr/recording-*` directory.
Original JPEGs are retained when their hash changes; every successful request
still has its own timestamp, latency, hash and file reference in `frames.jsonl`.
Failures are explicit journal entries. `summary.json` records achieved cadence,
stop reason and optional payload hash. Ctrl-C preserves the journal and summary.
The saved-JPEG budget excludes the journal and summary, whose growth is bounded
by the one-hour/10-fps invocation limits. Responses are limited to 8 MiB;
redirects and environment proxies are disabled. Credentials never enter outputs.
The recorder only requests screenshots; it cannot send input or reboot a machine.

A live N100 desktop trial captured 34 screenshots in ten seconds at requested
5 fps, with one failed request recorded. This establishes capture connectivity
and approximate throughput, not physical Tunix boot coverage. Original evidence
is in `build/linkr/recording-57eldwgc`. A subsequent read-only desktop survey
confirmed the existing ext2 `TUNIX` volume and mounted FAT32 ESP. Deployment and
one-time GRUB selection remain separate operations.

The remote GRUB survey reported UEFI, Secure Boot disabled/Setup Mode, an empty
listed GRUB environment, and `GRUB_DEFAULT=0`, hidden menu, timeout zero. A
syntax-checked proposed entry is retained at `build/linkr/n100-grub-entry.cfg`;
it chainloads `/tunix/diagnostic/tunix-diagnostic.efi` from label `TUNIX`.
It has not been installed. Before deployment, inspect the generated GRUB script's
`next_entry` handling and arrange recovery from a hung kernel; this Linkr API
provides input/capture, not a documented power-cycle operation. A later desktop
trial achieved 1.5 fps with no failures, so capture rate is variable and the
repeating guest report is essential. All retained journal image hashes checked.
