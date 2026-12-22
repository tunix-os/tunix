// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Passive, boot-local hardware tree and pollable change stream.
 * See @ref device_management "Device discovery and policy". No observation
 * identifier, path, alias or driver name is a capability.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

enum { TU_DEVICE_MANAGER = 592, TUNIX_DEVICE_MANAGER_VERSION = 1, TU_ROLE_DEVICE = 13 };

/** One bit per kind for watch filters. Zero selects every kind. */
enum tunix_device_kind {
    TU_DEV_PCI = 1,
    TU_DEV_USB,
    TU_DEV_INPUT,
    TU_DEV_DISK,
    TU_DEV_PARTITION,
    TU_DEV_POLICY, ///< Control event, never a hardware record.
    TU_DEV_KIND_END
};

#define TU_DEV_MASK(kind) (1u << ((kind) - 1u))

/** Probe hint only. The mount path independently validates the superblock. */
enum tunix_device_filesystem {
    TU_DEV_FS_UNKNOWN, TU_DEV_FS_EXT2, TU_DEV_FS_EXT4, TU_DEV_FS_FAT32
};

/** Ordered lifecycle transitions. ADD establishes an ID. REMOVE retires it
 * permanently. A policy reload is a request with no associated device ID. */
enum tunix_device_action {
    TU_DEV_ADD = 1,
    TU_DEV_READY,
    TU_DEV_CHANGE,
    TU_DEV_BIND,
    TU_DEV_UNBIND,
    TU_DEV_REMOVING,
    TU_DEV_REMOVE,
    TU_DEV_MEDIA,
    TU_DEV_FAULT,
    TU_DEV_RELOAD,
    TU_DEV_ACTION_END
};

enum {
    TU_DEV_F_READY = 1u,
    TU_DEV_F_BOUND = 2u,
    TU_DEV_F_REMOVING = 4u,
    TU_DEV_F_FAULT = 8u,
    TU_DEV_F_HUB = 16u,
    TU_DEV_F_DIAGNOSTIC = 32u,
    TU_DEV_F_WRITABLE = 64u, ///< Geometry only.
    TU_DEV_F_SCANNED = 128u, ///< Current disk layout has been inspected.
    TU_DEV_F_PS2 = 256u,
    TU_DEV_F_BUSY = 512u ///< Raw writer active. Affected partitions are withdrawn.
};

/** Strings are terminated. PCI class/subclass/interface use the low 24 bits,
 * as do the corresponding USB descriptor fields. The active driver is
 * populated only by the binding owner. Candidate is a reviewed default.
 */
struct tunix_device_record {
    uint64_t id, parent;     ///< Nonrecycled identity and parent ID. Zero means no known parent.
    uint64_t sequence;       ///< Last lifecycle change affecting this device.
    uint64_t source;         ///< PCI/USB inventory identity, input generation or disk identity.
    uint64_t revision;       ///< Block layout generation, zero if inapplicable.
    uint64_t first, sectors; ///< Start and length in logical sectors. Disks start at zero.
    uint32_t kind, flags;
    uint32_t unit;         ///< Disk ordinal, input index, USB downstream port, or partition number.
    uint32_t sector_bytes; ///< Logical sector size in bytes.
    uint32_t class_code;   ///< Class, subclass and programming interface, most significant first.
    uint32_t transport;    ///< TU_DISK_* from <tunix/hardware_info.h> for disks and partitions.
    uint16_t vendor, product, segment;
    uint8_t bus, slot, function, pci_revision;
    uint8_t filesystem, reserved; ///< TU_DEV_FS_* for partitions, zero otherwise.
    char candidate[64]; ///< Default driver basename, empty when no provider is enrolled.
    char driver[64];    ///< Bound executable, including a retained grant after failed retirement.
    char uuid[37], partuuid[37]; ///< Canonical filesystem and partition identifiers, if known.
    uint8_t padding[2];
};

/** A complete copied record, including the last description on REMOVE.
 * Sequence gaps are normal with filters. EOVERFLOW from read requires a new
 * snapshot. No intermediate pointer or kernel-owned capability is exposed. */
struct tunix_device_event {
    uint32_t version, action;
    struct tunix_device_record device;
};

/** User-owned storage. Initialize to zero. Reuse across snapshots and call
 * tunix_device_list_free once finished. Only successful results are usable. */
struct tunix_device_list {
    struct tunix_device_record* records;
    size_t capacity, count;
    uint64_t sequence;
    uint64_t reload; ///< Pending request, also survives a monitor overflow.
};

/** Applied policy, independent of a currently bound driver. Empty driver
 * uses the provider default. Alias is a single component under /dev/by-name. */
struct tunix_device_rule {
    uint64_t id;
    uint32_t mode, uid, gid, reserved;
    char driver[64], alias[256];
};

#ifdef __cplusplus
extern "C" {
#endif
/** Return values follow libc conventions. Failure returns -1 and sets errno.
 * Open a nontransferable CLOEXEC descriptor. Pass O_NONBLOCK or zero.
 * Poll and read whole events. Opening in capability mode fails with EPERM.
 * Duplicates share the cursor. POLLERR signals overflow until resnapshot. */
int tunix_device_watch(uint32_t kinds, unsigned flags);
/** Copy an ID-sorted inventory and advance the watch to its end. The watch
 * filter applies to records and events. With fd=-1 take an independent full
 * snapshot. Concurrent changes retry inside the library. The buffer may grow
 * or move. No events are consumed on failure, including ENOMEM. */
int tunix_device_snapshot(int fd, struct tunix_device_list* list);
/** Release the record buffer and zero the list. Safe on an empty list. */
void tunix_device_list_free(struct tunix_device_list* list);
/** Copy one current public record by boot-local ID. Avoids a second inventory
 * scan when resolving an enumerated object. ENODEV after withdrawal. */
int tunix_device_lookup(uint64_t id, struct tunix_device_record* record);
/** Resolve a metadata endpoint with READ and STAT rights. ENODEV after withdrawal. */
int tunix_device_from_fd(int fd, struct tunix_device_record* record);
/** Return applied settings for a live identity. EAGAIN while awaiting policy. */
int tunix_device_settings(uint64_t id, struct tunix_device_rule* rule);
/** Request an administrator reload. EBUSY if another is outstanding. EINTR
 * leaves an already submitted request in flight. Never replay automatically. */
int tunix_device_reload(void);
/** Wait for policy through the sequence observed at entry. This does not wait
 * for driver startup. ENOTCONN if absent, ECONNRESET if the manager retires. */
int tunix_device_settle(void);
#ifdef __cplusplus
}
#endif
