# Reboot and shutdown

`reboot` immediately requests an ACPI reset. `shutdown` immediately requests ACPI
S5 (soft off). Both take no arguments. The kernel admits unconfined effective
root in ordinary processes and signed init. They are available in
embedded `/bin` and newly created ext2 roots. Existing disk images are preserved;
use `/recovery/bin/reboot` or `/recovery/bin/shutdown` there, or copy the new tools
from `/recovery/bin` into the disk root.

### Power request admission

Libc exposes `tunix_power()` through `TU_POWER_CONTROL` in
`<tunix/power.h>`. Reserved syscall arguments must be zero.

| Condition | Outcome |
| --- | --- |
| Invalid operation | `EINVAL` |
| Caller lacks power-control authority | `EPERM` |
| Hardware ACPI runtime unavailable | `ENOTSUP`; the system keeps running. |
| Writable filesystem under construction or retaining unlinked inodes | `EBUSY`; retry after construction finishes or the retained files close. |

The commands act immediately. Save application-owned buffers before invoking
them. They do not send termination signals, run a service-stop phase or
provide scheduled shutdown and cancellation.

## Transition and storage lifetime

A sleepable control mutex serializes power transitions and writable filesystem
registration/retirement. Each writable FAT32/ext2 instance enrolls before any
on-disk mutation. Controller and filesystem registration tables grow on demand and
reuse vacated entries. A power request acquires
each filesystem's exclusive I/O lease, flushes through the normal block path,
and retains all leases. Final filesystem destruction serializes its last writes
with the same control mutex, so a disappearing mount cannot evade the flush.

S5 preparation and the final firmware transition run in scoped BSP context with
runtime evaluation admission retained. Filesystem and controller work keeps
scheduler-managed placement. Reboot
checks the FADT reset interface before freezing disks. Shutdown uses uACPI's S5
preparation, including firmware methods, before clean-state records are committed.
Preparation/flush errors release the acquired filesystem leases and return an
error. This is not a general rollback of arbitrary firmware AML side effects.

After preparation, filesystems write and flush their clean-state records while
still frozen. Boot-owned controller hooks then drain and stop NVMe through its
normal shutdown protocol, retaining backing. A close failure or firmware transition that returns causes a
fail-stop with storage/backing retained; applications must not resume writing to
closed mutators. This is a filesystem freeze, not a whole-machine driver unload
or service shutdown protocol. Other CPUs and interrupt workers remain available
for firmware and storage completion until the hardware transition.

Reset uses the FADT register/value via uACPI. A narrow committed-path write handles
an exact FADT-declared byte reset at I/O port `0xcf9`: generic AML access remains
blocked in the overlapping PCI configuration-port range. There is no guessed
reset-port, keyboard-controller, or triple-fault fallback. Other FADT address
spaces remain subject to existing ACPI access/ownership policy and have not been
qualified by these tests. Shutdown uses uACPI S5 entry; suspend/resume and native
`_OSC` ownership are not added by this work.

## Validation

Run VM targets sequentially:

```sh
make -j2 test-power
make -j2 test-power-uefi
make -j2 test-power-unsupported
make -j2 test-power-root
make -j2 test-power-root-uefi
```

The runner types each command into BusyBox and requires a QMP reset/shutdown event
whose origin is the guest, plus the ACPI transition marker. The opt-in PID 1 probes
reject invalid/reserved arguments, non-root callers and capability-confined root.
The unsupported profile verifies that commands fail without stopping the guest.

Disk-root profiles exercise retained-orphan refusal, then verify written bytes,
the ext2 clean flag and `e2fsck -fn` after actual reboot and shutdown. They use fresh
temporary disk images and reviewed ACS storage fixtures, never host block devices.
`ROOT_TRANSPORT=nvme` selects NVMe; `POWER_MIXED=1` enrolls an unused disk on the
other transport and verifies root selection and unchanged peer bytes.
Evidence is retained under `build/power-results`.

BIOS and OVMF/KVM reset/S5 are qualified. Native N100 reset and S5 were also
validated on 2026-10-30 through the USB shell: reboot returned to Linux without
manual intervention; shutdown removed video and the user confirmed physical
power-off, then powered it back on into Linux. The N100 uses the FADT-declared
byte reset at `0xcf9` with value `0x06`. See [hardware evidence](n100-hardware.md).
The native payload uses an embedded root, so it does not qualify native storage
flush or other firmware reset-register implementations.

The N100 NVMe read-only probe also completed normal controller SHN/SHST shutdown
and returned to Linux through the `reboot` command. This does not qualify native
filesystem writes or their flush durability; see [the hardware report](n100-hardware.md).

A later explicit native persistence profile also qualified writable ext2 close,
NVMe flush/shutdown and ACPI reboot on the N100. Text and a 1.85-MB executable
survived a subsequent Tunix boot; Linux independently checked exact bytes, the
clean state and offline e2fsck. This qualifies orderly reboot persistence, not
power-loss recovery or writable S5. See [the native write report](n100-hardware.md).

## Physical power button

Fixed ACPI power-button events and `Notify(0x80)` from a device matching
`PNP0C0C` latch a coalesced request. IRQ callbacks do no allocation, disk I/O or
reset. Other Notify events retain their observational behavior.
Root PID 1 outside capability mode consumes the latch using
`TU_POWER_TAKE_BUTTON` (0 means empty, 1 means one or more presses). Other
processes cannot steal the request, even with effective UID 0.

Init checks every 100 ms in its normal supervisor loop and launches `/bin/reboot`,
falling back to `/recovery/bin/reboot` only if the disk command is absent. Only
one reboot child is active at a time. A returned/refused transition is reported;
a later press can retry. The ordinary storage freeze/clean/ACPI path is unchanged.
This policy needs live SCI delivery, scheduling and init; it cannot recover a
complete kernel hang. A long physical button hold remains firmware/hardware policy.

Supported power VM profiles additionally inject QMP `system_powerdown` and require
a guest **reset**, proving the button went through init's reboot policy. With
`LOG_DISK=1`, root profiles also inspect the persisted kernel log through debugfs
after clean reboot/shutdown/button transitions, then run offline e2fsck.
