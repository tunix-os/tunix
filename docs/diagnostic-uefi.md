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

A boot-owned circular transcript captures plain kernel and terminal text,
including messages emitted before the display exists. It starts with 64 KiB
of bootstrap storage and expands before SMP according to discovered CPUs.
`DIAGNOSTIC_LOG_BUF_LEN=4M` sets a larger floor in diagnostic and survey images
through the `diagnostic_log_buf_len` boot argument. The request rounds up to a
power of two, up to 2 GiB. Allocation failure retries with the automatic size
before falling back to the bootstrap window.
Capture allocates nothing,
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
of read-only hardware operation. Board-specific physical DMA/IRQ qualification
is recorded separately in the N100 report. Optional
[diagnostic-profile disk logging](diagnostic-uefi-plan.md) is a separate extension;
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
The physical deployment attempts and subsequent successful initialization are
recorded below.

## Hardware overview

Each replay cycle starts with a five-second overview built from published boot
data: firmware type, CPU vendor/count, BSP CET and PCID state, INVPCID, advertised
WAITPKG/MWAITX, common-TSC qualification/frequency, RAM address ceiling, framebuffer
geometry/address, ACPI root/IOAPICs, ECAM windows, DMAR/IVRS presence, PCI discovery
state/counts and actual DMA/IRQ remapping activation. This is a fixed snapshot,
not a live monitor. CPU feature advertisement is explicitly distinct from CPL3
wait-helper qualification. Physical handoff is qualified only for the reviewed
N100 provider described in [the hardware report](n100-hardware.md). No new
configuration reads/writes or AML evaluation are performed for presentation.
Detailed firmware/device records remain available in the transcript pages.

`make -j2 test-diagnostic-overview` requires the second overview cycle using
framebuffer pixels with no serial device. The AMD-host run retained all first-cycle
transcript pages and verified the advertised wait features and inactive remapping
labels; evidence is in `build/diagnostic/overview-results`. The diagnostic GPR
instruction audit passed. Native N100 common-TSC, WAITPKG and controlled VT-d
activation subsequently passed; see [the hardware report](n100-hardware.md) for
the exact payloads, readbacks and limitations.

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

## First physical N100 boot (2026-10-30)

Committed source `da5c289` produced standalone EFI SHA-256
`7bdc06b8346a9953a32e5f383ba2cb5b430102ba51b63a9882e4d9cc3961927a`.
A fresh framebuffer-only OVMF smoke passed in
`build/diagnostic/screen-results/run-4tf9kwb3` before deployment.
The payload was copied to `/tunix/diagnostic/tunix-diagnostic.efi` on the existing
ext2 TUNIX volume and its on-disk hash verified. `/boot/grub/custom.cfg` now
contains the separately syntax-checked `tunix-diagnostic` chainloader entry.
The Linux default configuration was unchanged. `grub-reboot tunix-diagnostic`
set `next_entry`; the inspected generated GRUB script clears/saves that variable
before booting. GNOME inhibited the initial reboot; `systemctl reboot -i`
initiated the requested reboot. The temporary payload HTTP server was stopped.

Linkr evidence is under `build/linkr/recording-o9m64u1n` (original JPEGs and
per-request journal). The physical boot reached phase 17, ACPI namespace and
hardware runtime initialization, then stopped with a stable fatal band:
`acpi: initialization failed; firmware state retained`.
Frames 223 and 236 show the high-address framebuffer working at 800x600,
ACPI PM reference / 806400000-Hz TSC, four CPUs online, PCID enabled and
validated common TSC. These observations do not qualify userspace WAITPKG.
Frames 246, 250 and 256 capture SystemMemory operation-region mapping failures,
including BGNV, ITNV and CNVW.CWAR, followed by AML table-load failures.
The namespace reports adapter-failure=1 and roots=0. No userspace completion,
PCI enumeration or physical IOMMU activation is established by this attempt.

The exact mapping rejection is not yet diagnosed. Check the live-register
adapter's range/ownership admission and firmware page/cache policy with explicit
rejection diagnostics; do not bypass these checks merely to load the namespace.
After a manual power cycle, Linkr confirmed Linux returned. A subsequent
`grub-editenv` check showed `next_entry=` empty, verifying consumption of the
one-time selection.

### Mapping rejection diagnosis

The second physical boot used EFI SHA-256
`43cedba8b6c7eca3c45cb2db47454c20eba848796821d6cc2a8a27d7e78a96c0`.
The ACPI adapter now logs the failing admission stage and, for rejected firmware
pages, the immutable boot policy after VM locks have been released. Admission
rules are unchanged. The framebuffer-only smoke passed in
`build/diagnostic/screen-results/run-mehiek5o`, and all 168 audited production
objects retained the GPR-only contract.

`build/linkr/recording-7v7hw4zk` retained 310 successful captures and nine recorded
failures. Frame 143 identifies the first rejection: `\GMIO.PXCS`, address
`0xc00e2000`, length 32, `protected-hardware`. Frame 154 identifies
`\_SB.PC00.CNVW.CWAR`, address `0xc00a3000`, length 256, with the same reason.
Both fall within the firmware MCFG aperture. SystemMemory currently rejects
ECAM aliases so AML cannot bypass configuration ownership and access policy.
Frames 146/150 additionally show BGNV/ITNV targeting `0xffff0000`, length 43605,
with admitted=1, writable=0, WB=1, NVS=0. These may be secondary to the earlier
failed AML method; their root cause has not been established.

The next step is to inspect GMIO and related AML, then implement a checked
SystemMemory-to-PCI access adapter if those accesses require it. Preserve
MCFG ambiguity/range checks, configuration ownership, access widths and existing
PCI write restrictions. Do not permit unrestricted writable ECAM mappings or
make the later read-only range writable. The second boot remains a captured
phase-17 failure; another manual reset was requested.

### Checked ECAM SystemMemory adapter

Linux recovery after the second attempt was confirmed, including empty
`next_entry`. The existing N100 survey's disassembled AML was copied into
`build/linkr/aml` for inspection. GMIO reads the bridge secondary bus through
PXCS; CWAR describes the Wi-Fi function's configuration page. BGNV and ITNV
contain literal `0xffff0000`/`0xaa55` declarations in the surveyed SSDTs; treating
them as fallout from GMIO is not established.

A new SystemMemory wrapper routes complete single-function ECAM regions through
normal PCI handles. Ordinary regions delegate to upstream. The production pure
router and callback adapter passed sanitizer host tests covering nonzero segments
and bus starts, ambiguous/partial/cross-function extents, overflow, access bounds,
unsupported widths, protected-header refusal and failed-attachment cleanup.
`test-pci`, framebuffer-only boot (`run-x32629t0`) and the 169-object GPR audit
passed. UEFI ACPI hardware regression passed all Q35/i440FX cases, with one
initial i440FX OSC-type startup timeout before kernel output. That case and the
remaining OSC-control case passed without source changes in the separate
`build/acpi-hardware/ecam-retry` directory. Original timeout evidence remains in
`build/acpi-hardware/results`.

The deployed EFI hash for this adapter is
`be2a4898040856877aca81e8eec4a84237181e23d0c22ab023ccbd3432cd455a`.
The previous payload is retained on TUNIX as
`tunix/diagnostic/tunix-diagnostic.efi.before-ecam-adapter`.

Third-boot screenshot transcriptions are retained in
`build/linkr/recording-1aw2s2q0/screenshots.txt`; original images were removed.
The original GMIO/PXCS and CWAR failures no longer appear; the DSDT and
xh_adl_N table-load errors are gone. The interpreter reports 14 AML blobs with
two errors rather than four. Frames 122/125 show the remaining BGNV/ITNV
read-only page-policy refusals at `0xffff0000`; frame 129 retains the phase-17
panic. No complete namespace or userspace startup is claimed. The next step is
to support checked read-only firmware SystemMemory views while keeping stores
forbidden, rather than requiring every read to acquire a writable mapping.
A manual reset was requested after capturing the failure.

### First complete physical diagnostic boot

The read-only firmware mapping update booted successfully on 2026-10-30 using
EFI SHA-256 `42bc6444d3a6eae5d877c18974b27ee0dea1e14be606e9c59135dbac708b1bc9`.
SystemMemory preserves per-page EFI write protection and cache policy, with a
software store check before the native access. Required-writable callers such
as FACS retain their previous default. The VM runtime test checks actual
read-only leaf permissions, shared backing/cache and retirement; host tests
cover EFI RO, WP and RP attributes.

`build/linkr/recording-mlgxgng4` contains 858 successful captures, ten explicitly
recorded failures, 140 distinct JPEGs and `evidence-index.json` pointing to the
completion screen, overviews and all 14 transcript pages. All retained hashes
were checked. The three-minute capture achieved 4.77 fps. The transcript reports
start=0, dropped=0, limited=0. The N100 remains running the repeating report;
no reset is needed for diagnostic recovery.

Observed physical results:

- All 14 AML blobs loaded successfully; namespace initialization reports 316
  devices and one thermal zone, one accepted PCI root, 129 firmware resource
  reservations and seven enabled GPEs. SCI uses GSI 9, high/level.
- Read-only ECAM inventory completed with 20 PCI functions. DMAR is present;
  physical DMA and interrupt remapping remain unqualified and inactive.
- Four CPUs are online; BSP CET and PCID are active; INVPCID and WAITPKG are
  advertised. The high-address 800x600 framebuffer works.
- Signed diagnostic PID 1 reached ring 3, verified its embedded root/console,
  completed monotonic clock/timer sleep checks, and remained online.
- This boot selected the reference common clock: common-TSC qualification is
  false and its published frequency is zero. Earlier attempts selected validated
  TSC, so qualification stability remains follow-up work. This is not physical
  CPL3 WAITPKG qualification. Firmware reports no PS/2 controller; USB input and
  NVMe storage drivers are still separate work.

Validation evidence: host memory-policy tests and the diagnostic GPR audit
passed. Default UEFI Q35 mapping/controller/keyboard/RAM refusals and the
OSC-type case passed. Other attempts timed out before kernel output or during
early clock calibration (after the RTC line), before ACPI runtime initialization;
retain `readonly-acpi-regression.log`, `readonly-acpi-remainder.log` and
`readonly-acpi-final.log` under `build/linkr`. The remaining Q35 OSC-control and
all six i440FX cases passed with explicit `-machine hpet=off`, retained in
`build/acpi-hardware/readonly-nohpet` with actual command JSON. This qualifies the
ACPI cases with the PM reference; it does not resolve the HPET/startup stalls.
Explicit MWAITX service execution passed on the AMD host with 1621 worker and
177 dispatcher hardware attempts and zero PAUSE fallback.
AUTO and masked-fallback service runs also passed sequentially. AUTO recorded
1717 worker and 229 dispatcher hardware attempts with zero PAUSE fallback;
masking WAITPKG/MWAITX/PCID produced zero hardware attempts and exercised the
software fallback. Logs are `build/linkr/readonly-service-{mwaitx,auto,fallback}.log`.
These are AMD-host KVM results, not N100 WAITPKG qualification.

## Common-clock and IOMMU admission survey

Diagnostic boots now preserve TSC calibration extrema, each CPU's local rate and
reference bracket, and the first common-clock rejection reason with its CPU,
round and raw timestamps. The 50-us remote-sample/epoch bounds and rate admission
policy are unchanged. A slow sample and a clock disagreement are reported
separately; neither silently qualifies the clock.

PID 1 reports the existing libc startup fault probe's usable wait mask alongside
CPUID features and the common TSC frequency. If WAITPKG is usable, it executes
32 bounded UMONITOR/UMWAIT helper calls with the production 500-ns/4096-tick cap.
This proves CPL3 execution only: it does not establish residency, useful latency
or monitored-store wake behavior. An unqualified clock skips these calls.

The IOMMU survey prints copied DRHD/RMRR records and each enumerated function's
bus-master snapshot and production scope-resolution result. It does not read
engine MMIO, alter PCI configuration, quiesce devices or grant ownership. In
particular, the current resolver rejects reserved-memory obligations globally;
a `reserved-memory` result is a policy refusal, not evidence that the endpoint
is physically unroutable. Physical activation still requires a reviewed provider.


Screenshot retention: the user requested text extraction followed by image
removal. Existing Linkr recordings now contain `screenshots.txt` and frame/hash
metadata; historical JPEG names identify transcript sections. Raw OCR can
misread console glyphs, so key measurements are manually checked separately in
`build/linkr/verified-results.txt`. Remove obsolete transfer copies and staging
data once their evidence is preserved.


The subsequent native WAITPKG workload tests expired and increasing deadlines,
the immutable OS cap and cross-core monitored stores. It reports PASSED only
with sufficient non-migrating samples, a post-store global-visibility fence and
an early-return distribution relative to the timer baseline. Insufficient
hardware/sample evidence reports INCONCLUSIVE or SKIPPED. Normal boots retain
the production wait policy and do not run this workload. See the final native
qualification and VT-d survey in [the hardware report](n100-hardware.md).
