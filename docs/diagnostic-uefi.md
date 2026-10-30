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

This is the first stage of the screenshot-based bring-up workflow. Existing
boot logs report firmware/framebuffer, CPU/clock, ACPI and PCI/IOMMU progress.
Bounded log retention, numbered report pages, automatic replay and the Linkr
recorder are follow-up work; this target does not yet preserve scrolled output.
Early failures before framebuffer initialization can still be serial-only.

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
direct Multiboot2 loading. Verify the installed GRUB supports the selected path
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

Two earlier VM attempts timed out before kernel serial output; subsequent boots
of the unchanged images completed. The cause has not been established or fixed.
Retain `validation.log` and `validation-final.log` alongside the passing evidence;
the planned early checkpoints should help distinguish such failures during
physical bring-up. No physical deployment or boot has been validated yet.
