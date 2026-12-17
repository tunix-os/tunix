# Reboot and shutdown

`reboot` and `shutdown` ask init to stop the system and then perform an ACPI
reset or S5 power-off. Both take no arguments. A successful command confirms
that the request was queued. Save interactive application work before
running either command. Use the copies in `/recovery/bin` on an older disk
installation.

| Order | Owner and behavior |
| --- | --- |
| 1. Ordinary daemons | Init sends SIGHUP to runsvdir, which asks its runsv children to stop the daemons, run finish hooks, and drain logs. Their process group gets a three-second grace period. Anything left takes part in the user-process drain. |
| 2. User processes | Init suspends normal supervision. The kernel sends one SIGTERM per ordinary process, including sessions and detached processes. After two seconds, init escalates remaining clients to SIGKILL. A process-admission fence prevents forks from extending the drain. |
| 3. Tunix services and drivers | Init retires the display policy, storage broker, account, compatibility, and network providers. It then stops input and terminal service and retires NIC and GPU drivers. Supervised providers receive their existing stop-channel close before any forced signal. |
| 4. Storage and firmware | The kernel waits for process retirement, freezes writable filesystems, flushes dirty data, marks them clean and drains storage controller shutdown hooks. It then calls firmware. |

### Power request admission

Libc exposes `tunix_power()` through `TU_POWER_CONTROL` in
`<tunix/power.h>`. Reserved syscall arguments must be zero.

| Condition | Outcome |
| --- | --- |
| Invalid operation | `EINVAL` |
| Caller lacks power-control authority | `EPERM`. Only unconfined effective root can submit a request. Signed PID 1 owns the drain and final transition. |
| Missing firmware support or disabled ACPI runtime | `ENOTSUP`; the system keeps running. |
| Another request is pending or active | `EBUSY`. The original request owns the transition. |

Shutdown can wait for in-flight file and device retirement after sending
SIGKILL. Init keeps waiting if retirement is slow. The kernel starts the
storage/firmware phase only after all other registered processes have retired.

## Transition and storage lifetime

A sleepable control mutex serializes power transitions and writable filesystem
registration and retirement. Each writable ext4, ext2 or FAT32 instance enrolls before any
on-disk mutation. Controller and filesystem registration tables grow on demand and
reuse vacated entries. A power request acquires
each filesystem's exclusive I/O lease and retains all leases through power-off.
On [ext4](ext4.md) this also drains journal transactions and checkpoints before
the final device flush. Final filesystem destruction serializes its last writes
with the same control mutex, so a disappearing mount cannot evade the flush.

S5 preparation and the final firmware transition run in scoped BSP context with
runtime evaluation admission retained. Filesystem and controller work keeps
scheduler-managed placement. Reboot
checks the FADT reset interface before freezing disks. Shutdown uses uACPI's S5
preparation, including firmware methods, before clean-state records are committed.
Preparation/flush errors release the acquired filesystem leases and return an
error. This is not a general rollback of arbitrary firmware AML side effects.

After preparation, filesystems write and flush their clean-state records while
still frozen. Kernel storage drivers stay available for that work. Boot-owned
controller hooks then drain and stop NVMe through its normal shutdown protocol,
retaining backing. A close failure or firmware transition that returns causes a
fail-stop with storage backing retained. Other CPUs and interrupt workers remain
available for firmware and storage completion until the hardware transition.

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

Disk-root profiles hold an orphan inode in a stopped process and require the
SIGKILL phase before service teardown. They verify written bytes, clean
filesystem state and `e2fsck -fn` after reboot and shutdown. The default root is
ext4. Repeat with `ROOT_FS=ext2` for the alternate format. They use fresh
temporary disk images and reviewed ACS storage fixtures, never host block devices.
`ROOT_TRANSPORT=nvme` selects NVMe; `POWER_MIXED=1` enrolls an unused disk on the
other transport and verifies root selection and unchanged peer bytes.
Evidence is retained under `build/power-results`.

The production TVVT demo also passed S5 from its zsh PTY. A runit finish hook
and an ordinary process's SIGTERM handler wrote markers in that order.
`e2fsck -fn` accepted the resulting image.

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

Init checks every 100 ms in its normal supervisor loop and queues the same
orderly reboot request used by the command. A press during a pending or active
transition leaves that transition in control.
This policy needs live SCI delivery, scheduling and init; it cannot recover a
complete kernel hang. A long physical button hold remains firmware/hardware policy.

Supported power VM profiles additionally inject QMP `system_powerdown` and require
a guest **reset**, proving the button went through init's reboot policy. With
`LOG_DISK=1`, root profiles also inspect the persisted kernel log through debugfs
after clean reboot/shutdown/button transitions, then run offline e2fsck.
