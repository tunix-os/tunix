# USB implementation checkpoint

The accepted architecture is kernel xHCI/USB ownership, a signed userspace HID/input
service, and a private shared input/terminal link. Kernel foreground authority and
userspace terminal line discipline remain intact. See [implemented contracts](usb.md)
and [hardware delegation](hardware-delegation.md).

| Stage | Current state |
| --- | --- |
| 1. Framework and real-device survey | Typed transport contracts, checked descriptors and Linkr survey complete. |
| 2. Protected xHCI startup | Ring/context/scratchpad setup, command DMA and remapped MSI qualified in QEMU and on both N100 controllers. |
| 3. Enumeration and lifetime | USB 2 root/composite/hub enumeration, persistent workers, generation-bound reports and Disable Slot retirement implemented. QEMU hotplug passes; native diagnostic retirement passes. |
| 4. Input-service authority | Signed role 5, private interface snapshots, copied report queue and asynchronous bounded HID output requests implemented. No userspace MMIO/DMA/IRQ grants. |
| 5. Keyboard interpretation | Bounded HID arrays/bitmaps/IDs, US layout, modifiers, rollover, repeat and LED reports implemented. PS/2 normalizes key state into the same service when USB_BOOT is enabled. |
| 6. Terminal integration | Private process-bound shared ring, peer closure/re-enrollment, inert fork inheritance and ordinary terminal foreground/line/signal handling implemented. |
| 7. Qualification | Host sanitizer suite and explicit MWAITX/AUTO/masked service execution pass. Final BIOS/UEFI Intel/AMD runtime matrix passes, including service restart and three hotplug generations. USB-only canonical/raw input and BusyBox job control pass the same four profiles. Native BusyBox typing/editing/job control, lock/repeat behavior and LED transfer completion now pass. Physical unplug/reconnect remains pending. |

The initial implementation intentionally bounds controller/interface counts and
contains an entire controller on uncertain transfers or malformed devices.
Per-device error recovery, USB 3 device protocols, USB storage, additional host
controllers, complex HID layouts and PS/2 LEDs remain outside current support.
Unknown physical platforms are not authorized by this work. Concurrent managed
NIC grants with USB startup remain excluded pending shared-unit containment review.

The N100 Linkr gadget is 1d6b:0104, high speed, directly on PCH USB 2 port 3.
Its 91-byte configuration has three HID interfaces: boot keyboard interface 0
(report descriptor 60 bytes, IN81/OUT01 packet 8 interval 4), nonboot HID interface
1 (descriptor 68, IN82 packet 7 interval 2), and boot mouse interface 2 (descriptor
61, IN83 packet 5 interval 4). High-speed intervals are exponential, not raw ms.
The internal 8087:0026 Bluetooth device is on port 10 with 200 configuration bytes;
enumeration does not enable a Bluetooth driver.

Native fixes: configure the USB device before requesting interface HID descriptors;
recognize Endpoint Not Enabled notifications from a closing endpoint's in-flight
doorbell without treating them as transfer completion. Successful Disable Slot
completion still gates reuse. Native diagnostic payload and results are recorded
in [the hardware report](n100-hardware.md). Screenshots are transcribed, checked
and deleted; only concise evidence is retained locally.

Use the commands in usb.md. Run VMs sequentially and do not confuse emulator
functional coverage with hardware or performance qualification. Continue native
bring-up with `make usb-hardware-uefi` and the one-time GRUB workflow; never
change the default boot or install onto a host disk as part of a build target.
