# Device discovery and policy {#device_management}

The kernel publishes a boot-local tree of hardware and logical endpoints.
A device ID identifies one lifetime. It never authorizes access. The signed
`device-srv` evaluates declarative policy for that tree. PID 1 keeps the driver
supervisors and their private connection directories.

## Where the information comes from

| Owner | Evidence | Boundary |
| --- | --- | --- |
| PCI discovery | Segment, BDF, bridge ancestry, vendor, product, class, revision | A matching ID alone cannot establish eligibility. PCI enumeration is boot-time. |
| PCI providers | Candidate after provider enrollment, binding on grant, unbinding after retirement | Group exclusion, image verification, DMA, IRQ and quarantine stay with the existing owners. |
| xHCI | Controller PCI function, hub parent, physical port, descriptor and retirement | A reused slot or port gets a fresh identity. Retained DMA stays retained. |
| Physical input registry | PS/2 or a particular USB HID interface | Public records contain no reports. The input service owns the raw interface. |
| Block layer | Transport attachment, geometry and disk ordinal | An offline USB disk cannot retarget its old ordinal. |
| Partition parser | Validated extents and layout revision, filesystem and partition identifiers | Names are hints. Recheck current layout and obtain a [storage grant](storage-capabilities.md) for data. |
| VFS | Device nodes and relative links in the existing devfs mount | Directory reachability follows the caller's mount namespace. Static console, PTY and descriptor aliases keep their own lifetimes. |

Watch a devfs directory with [inotify](fsnotify.md) to refresh a list of
visible names after policy publication. Use the device journal for hardware
lifetimes and driver decisions. A name can disappear and later identify a
different device.

Use the [hardware queries](hardware-observation.md) for subsystem-specific
details. Their generation counters belong to distinct registries. Joining those
counters alone cannot close the race between enumeration and subscribing for
changes. The device tree has its own change sequence for this purpose.

Policy never performs PCI configuration, reads HID reports or authorizes raw
disk I/O. Boot-root discovery and early recovery work without a device manager.
A desktop session or message bus is unnecessary for hardware admission.

On a normal boot, init starts the manager after choosing the root and waits
for the first policy publication before starting optional drivers. Partition
scans can finish later. A transiently busy medium leaves the other disks
eligible for scanning. New events wake the manager during the retry delay.

## Inspect a machine

| Command | Result |
| --- | --- |
| `devctl tree` | Hardware ancestry, including bridges, hubs and partitions. |
| `devctl list [KIND]` | Flat snapshot. Choose `pci`, `usb`, `input`, `disk` or `partition`. |
| `devctl info ID` | Current identity, source, flags and applied settings. |
| `devctl info /dev/disk0p1` | Resolve an open metadata descriptor. This also works through a link. |
| `devctl drivers` | Compare each PCI provider's candidate, rule preference and active binding. |
| `devctl monitor [KIND]` | Follow future changes. `policy` selects reload requests. A slow reader reports lost history and prints a replacement snapshot. |
| `devctl reload` | Ask the service to reread its rules and wait for the result. Requires machine administration rights. |
| `devctl settle` | Wait for reconciliation through the sequence observed on entry. |

For example, run `devctl monitor usb` in one terminal and reconnect a USB device.
Use `devctl settle` and `devctl tree` in another terminal to see the resulting
nodes. A ready USB device may have no supported class driver. A settled tree
can include faults or a disk held by a raw writer. Neither command waits for
a future plug, driver startup or mount.

## Identity and naming

| Path | Meaning |
| --- | --- |
| `/dev/pci/ssss:bb:dd.f` | PCI function at a segment, bus, device and function address. |
| `/dev/usb/usbN` | USB inventory identity, independent of the controller's reusable slot. |
| `/dev/input/inputN`, `/dev/input/ps2` | Physical input interface. |
| `/dev/diskN`, `/dev/diskNpM` | Disk ordinal and partition number. |
| `/dev/by-id/ID` | Same metadata inode as the canonical name for this lifetime. |
| `/dev/disk/by-uuid/UUID`, `/dev/disk/by-partuuid/PARTUUID` | Relative links for recognized filesystem and partition identifiers. |
| `/dev/by-name/NAME` | Relative link requested by a rule. |

**These are read-only metadata endpoints.** Open one with `O_RDONLY` and call
`tunix_device_from_fd`. A byte read returns `ENOTSUP`. A writable open fails even
for root. A withdrawn endpoint reports `POLLHUP` and queries return `ENODEV`.
A new device on the same port cannot inherit the old descriptor.

Links point to the device's boot-local ID. If several live records claim one
link, the entire conflict is hidden until it resolves. A cloned filesystem
therefore has two accessible partition nodes and no arbitrarily chosen UUID
link. Policy and names update together. Removal takes effect immediately,
including while the service is down.

A disk scan runs in thread context at the manager's request. It uses the
same layout serialization and identifier decoders as storage administration.
Snapshots never probe the medium. A scoped raw writer withdraws only its
partition. Siblings retain their IDs, open descriptors and links. A layout
edit or whole-disk writer withdraws every partition on the disk. After the
edit or the last writer close, the manager probes the withdrawn slots and
publishes fresh IDs. USB removal can cancel publication without waiting for
I/O on the controller being retired.

## Rules

Packages install `/usr/lib/tunix/device-rules.d/*.rules`. Put local policy in
`/etc/device-rules.d/`. Both trees and the files must be root-owned, readable
by the service and free of group or other write permission. Directory walks
reject symlinks. A missing directory is empty.

Files are processed in bytewise filename order. A local file replaces the
package file of the same name, even if empty. Lines contain whitespace-separated
`key=value` fields. A `#` starts a comment. Include one `kind` and at least
one action per rule. All tests must match. The last matching assignment wins
**per field**. There is no shell, interpolation or program execution.

Example `/etc/device-rules.d/80-local.rules`

```text
# Match a specific ext filesystem across USB port and disk number changes.
kind=partition transport=usb uuid=5072fb5c-3c45-4c2d-91bb-8337be3e202a alias=backup

# Use the actual GID of a dedicated system group, here 985.
kind=input parent_kind=usb mode=0440 gid=985

# Ask for the recovery copy on the next controlled start.
kind=pci candidate=virtio-net-drv driver=embedded
```

| Match field | Accepted value |
| --- | --- |
| `kind`, `parent_kind` | One of the five hardware kinds. Parent tests examine the immediate parent. |
| `vendor`, `product` | Four hexadecimal digits on PCI or USB. `parent_vendor` and `parent_product` test the parent. |
| `class` | Two, four or six hexadecimal digits matching a class, class/subclass or full PCI, USB or input tuple. |
| `transport` | `ahci`, `nvme` or `usb` for a disk or partition. |
| `uuid`, `partuuid` | Full partition record identifier. Supports ext UUIDs, FAT serials, GPT GUIDs and MBR signature-slot names. Hexadecimal case is normalized. |
| `candidate` | Exact PCI provider default, such as `e1000e-drv`. |

| Action | Meaning |
| --- | --- |
| `mode`, `uid`, `gid` | Octal read bits and decimal ownership. Defaults are `0444`, UID 0 and GID 0. Only node access changes. Public observation remains available. |
| `alias` | One ASCII name using letters, digits, dot, underscore or hyphen. Use `-` to clear. Path separators, `.` and `..` are invalid. |
| `driver` | For an enrolled PCI candidate, request `off`, `default`, `embedded` or an installed `NAME-drv`. |

Run `devctl reload` after editing. One invalid rule rejects the replacement
as a whole. Only one request can be outstanding (`EBUSY`). A signal can interrupt
the caller without cancelling a submitted request. Check the result with
`devctl settle` and `devctl info` before deciding whether to request another
reload.

### Who can start a driver?

1. The provider verifies the hardware and publishes its candidate.
2. PID 1 requests a controlled launch for an exact instance. An explicit
   [driverctl selection](tpkg.md) takes precedence over the device rule.
   Without either override, the provider default applies.
3. The kernel validates the selected image, driver API, role and device match.
   An invalid explicit choice fails admission. The grant must still refer to
   the selected device.
4. The grant owner publishes the actual binding. It reports unbinding only
   after retirement. Failed retirement reports a fault and preserves quarantine.

Reload changes the **next** launch. It never detaches a running owner or
enables an unsupported device. The manager has no driver launch, DMA, IRQ or
raw media grant. A service restart preserves the last complete policy and
starts with a fresh snapshot. If rule loading fails without a previous
decision, new nodes get mode zero and automatic driver selection is disabled.

## Native client API

Include `<tunix/device_manager.h>` and link with `-ltunix-device`.
`tunix-core` supplies `/lib/libtunix-device.so.1`, the service and default
rules. `tunix-devel` includes the headers, link name and static archive.
`tunix-tools` supplies `devctl`.

The [driver grant API](device-contract.md) in `<tunix/device.h>` has a
separate `TUNIX_DEVICE_MANAGER` operation for authorized grant managers.
A watch descriptor cannot issue those operations. Use the public inventory
API below for discovery in ordinary applications.

Open the watch **before** taking the snapshot. A successful snapshot on
that descriptor replaces the caller's view and positions the next read
immediately after that view. A standalone `tunix_device_snapshot(-1, &list)`
does not advance any reader.

```c
#include <tunix/device_manager.h>
#include <errno.h>
#include <unistd.h>

/* The caller supplies callbacks that copy any records it needs to retain. */
int follow_usb(void (*replace)(const struct tunix_device_list *),
               void (*change)(const struct tunix_device_event *))
{
    struct tunix_device_list list = {0};
    int fd = tunix_device_watch(TU_DEV_MASK(TU_DEV_USB), 0);
    if (fd < 0)
        return -1;
    int result = -1;
    while (tunix_device_snapshot(fd, &list) == 0) {
        replace(&list);
        for (;;) {
            struct tunix_device_event events[8];
            ssize_t n = read(fd, events, sizeof events);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && errno == EOVERFLOW)
                break;
            if (n <= 0) {
                result = (int)n;
                goto done;
            }
            for (size_t i = 0; i < (size_t)n / sizeof *events; ++i)
                change(&events[i]);
        }
    }
done:
    {
        int saved = errno;
        tunix_device_list_free(&list);
        close(fd);
        errno = saved;
    }
    return result;
}
```

| Contract | Behavior |
| --- | --- |
| Filtering | OR kind masks together or use zero for all. A filtered child can refer to a parent outside the snapshot. |
| Delivery | Read one or more complete events. A buffer smaller than one event gives `EMSGSIZE`. `O_NONBLOCK` returns `EAGAIN` when caught up. Use `poll` with `POLLIN`. |
| Lifetime | `ADD` establishes an ID. `REMOVE` carries its last record. Apply other device events as replacements by ID. `RELOAD` is a control request, separate from hardware. |
| Overflow | `POLLERR` and `EOVERFLOW` persist until a successful resnapshot. Gaps between sequence numbers are normal. Only loss of a selected kind invalidates a reader. |
| Confinement | Watches are close-on-exec. Duplicates share a cursor. Open before entering capability mode. A confined process can still resnapshot its watch or inspect an authorized open node. |
| Policy | `tunix_device_settings` returns `EAGAIN` before publication and `ENODEV` after withdrawal. `settle` can fail with `ENOTCONN` or `ECONNRESET` across service exit. |

Subscribers share a charged event journal. Capacity grows with the live tree
and is released after the last watch closes. Per-kind indexes allow a quiet
reader to skip unrelated events. Publishing never waits for a reader or
allocates inside the catalog lock. The manager coalesces bursts with a
snapshot, prepares a complete replacement and retries if the tree changed
before publication.

## Interfaces for ported applications

| Consumer | Interface | Data source |
| --- | --- | --- |
| A port expecting libudev | [Enumeration, lookups and a monitor FD](desktop-bus.md#libudev-subset) | The same native snapshot and event journal |
| A system bus client | [ObjectManager and storage interfaces](desktop-bus.md#storage-objects-and-permissions) | The unprivileged device bridge |
| A desktop requesting a mount | [Interactive removable media](storage-capabilities.md#interactive-removable-media) | Signed storage policy and a one-use mount ticket |

These interfaces preserve lifetime IDs. A successful lookup or a bus name
cannot grant raw device access.

## Validation

| Target | Coverage |
| --- | --- |
| `test-device-catalog` | Host stress, filtered loss, name collisions, parser and override rules. |
| `test-device-manager`, `test-device-manager-uefi` | Live shared library, devfs, USB unplug and reuse, storage changes, overflow, confinement, Ctrl+C in the monitor, interrupted reload and manager replacement. Select `IOMMU_TEST_VENDOR=amd` or `intel`. |
| `test-service-images`, `test-service-images-uefi` | Boot verification of the signed service, including rejection of a changed executable. |
| `test-storage-tools`, `test-storage-tools-uefi` | Compare the partition link and the reported GPT identifier with the final on-disk bytes. Set `STORAGE_TEST_TRANSPORT=nvme` to include a larger inventory and blank disks. |
| `test-disk-drivers` | Boot selection, administrator precedence, invalid policy and image verification. |
