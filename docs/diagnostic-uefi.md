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

Use the screen transcript when storage or serial output is unavailable.
The optional [disk collector](kernel-log.md#file-backed-diagnostic-capture)
requires a writable installation. The preflight profile never selects a disk
as a log destination.

## Boot evidence and fatal output

The diagnostic standalone GRUB payload embeds its own font and displays a
two-second handoff notice before entering the kernel. Kernel checkpoints identify
the operation about to run, from descriptor/memory initialization through clocks,
SMP, ACPI, PCI, IOMMU admission and userspace startup. The transcript begins with
a Git build label and compilation time. These are diagnostic labels, not an
authenticated source manifest; retain the actual image hash with captures.

### Capturing and replaying the transcript

| Phase | Bounds and observable behavior |
| --- | --- |
| Before SMP | The boot-owned ring captures plain kernel and terminal text, including pre-display output. Start at 64 KiB and expand for discovered CPUs. `DIAGNOSTIC_LOG_BUF_LEN=4M` sets a diagnostic/survey floor via `diagnostic_log_buf_len`. Round up to a power of two through 2 GiB. On allocation failure retry automatic size, then retain bootstrap storage. |
| Write and read | Capture allocates nothing, needs neither GS nor a clock, and never waits on an interrupted writer. Record up to 4,096 bytes per write. Reads return up to 512 bytes and explicitly report busy or overwritten data. |
| Interpret counters | Count overwritten bytes, spans dropped on contention and writes reaching the per-write limit. The last count includes strings exactly 4,096 bytes long. The ring lives only in RAM. |
| Replay on screen | Ten seconds after init launch a kernel thread takes one snapshot. It displays 16 body rows for three seconds per numbered page and repeats. A failed copy is marked PARTIAL. Later events remain in the live ring. Replay avoids recapture, sleeps outside log/display locks and yields to the fatal band. |

After permanent paging maps GOP, the diagnostic profile initializes the display
before expanding the allocator to all RAM, then replays up to 4 KiB of early
messages. No kernel drawing is possible before that mapping succeeds; a failure
there can only be localized to the last captured GRUB notice. Firmware/video mode
changes may temporarily blank the display. Optional COM1 mirroring has bounded
polling and retires the sink after a timeout, so it cannot hold up this profile.

Diagnostic PID 1 has no terminal service: its early console writes are mirrored
to GOP and the replay ring in this build. Normal terminal-service EMIT remains
serial-only because terminal-srv publishes screen cells separately.

Ordinary diagnostic output uses the top 20 rows. The bottom five rows are reserved
for the first fatal owner, which writes directly without the ordinary renderer's
lock, cursor or cell buffer. Other CPUs and interrupted normal writers cannot
overwrite that band. The fatal record retains the current phase and bounded
message separately from the transcript; fatal exceptions include vector, error,
RIP and CR2 there. Subsequent ordinary display writes are suppressed. This does
not stop other CPUs or recover damaged paging/framebuffer hardware. Normal builds
retain their 25-row console and do not link the diagnostic transcript/workload.

## One-time GRUB deployment

A one-time entry in an existing Linux GRUB installation can load the
payload from a filesystem GRUB can read. Leave the ordinary boot default
intact. The kernel runs from memory after GRUB transfers control.

Before deployment, inspect the remote system's actual GRUB configuration,
filesystem UUIDs, Secure Boot state and available space. Confirm the label is
unique and identify the intended partition before copying. Do not write the
whole `.img` onto an existing partition, replace `EFI/BOOT/BOOTX64.EFI`, or change
the default OS. A suitable separate payload location is
`/tunix/diagnostic/tunix.elf` on the selected filesystem.

This example uses a filesystem labeled `TUNIX`. Adjust the selector to the verified volume.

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
direct-ELF entry above does not supply it.

Verify GRUB supports the selected path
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

## Linkr recorder

`python3 tools/linkr_record.py --seconds 900 --fps 5 --max-mib 256
--image build/diagnostic/images/tunix-diagnostic.efi` records the remote screen
using `Linkr_IP` and `Linkr_TOKEN` from the environment. Put the command on one
line. Each invocation creates a distinct `build/linkr/recording-*` directory.
Original JPEGs are retained when their hash changes; every successful request
still has its own timestamp, latency, hash and file reference in `frames.jsonl`.
Failures are explicit journal entries.

`summary.json` records achieved cadence,
stop reason and optional payload hash. Ctrl-C preserves the journal and summary.
The saved-JPEG budget excludes the journal and summary, whose growth is bounded
by the one-hour/10-fps invocation limits. Responses are limited to 8 MiB;
redirects and environment proxies are disabled. Credentials never enter outputs.
