// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Descriptor-scoped storage administration, independent of pathnames.
 * Device IDs describe boot-long attachments; only an admitted handle grants IO.
 * Grants attenuate operations, source/sector extent and editable partition slots.
 * Mount/namespace authority remains the separate tunix_mount_control contract. */
#pragma once
#include <stdint.h>
#include <tunix/login.h>

#define TUNIX_STORAGE_VERSION 1
#define TUNIX_STORAGE_EDIT_SLOTS 128 ///< Number of bits in the v1 edit authority mask.
#define TUNIX_STORAGE_PARTITIONS TUNIX_STORAGE_EDIT_SLOTS ///< Legacy edit-mask name.

enum tunix_storage_right {
    TU_STORAGE_PROBE = 1,  ///< Bounded partition-layout inspection, not arbitrary contents.
    TU_STORAGE_READ = 2,   ///< Open a sector-extent-scoped raw reader.
    TU_STORAGE_WRITE = 4,  ///< Open a scoped raw writer; overlapping active backing refuses it.
    TU_STORAGE_LAYOUT = 8, ///< Stage partition-table edits; no data writes or boot-code changes.
    TU_STORAGE_DELEGATE =
        16, ///< Derive narrowed grants; FD TRANSFER separately controls passing handles.
    TU_STORAGE_LAYOUT_META = 32, ///< Change disk GUID/signature or table format, within LAYOUT.
    TU_STORAGE_RIGHTS = 63
};

enum tunix_storage_operation {
    TU_STORAGE_OPEN = 0,   ///< Privileged ambient admission; signed services need delegated grants.
    TU_STORAGE_NARROW = 1, ///< New immutable handle, never adds authority.
    TU_STORAGE_INSPECT = 2, ///< Readable immutable layout/geometry snapshot FD.
    TU_STORAGE_IO = 3,      ///< New raw data FD. flags is requested READ and/or WRITE.
    TU_STORAGE_EDIT = 4,    ///< New staged layout FD; no exclusive medium ownership while planning.
    TU_STORAGE_COMMIT =
        5, ///< Validate/recheck and commit one edit FD, with no post-commit copyout.
    TU_STORAGE_REQUESTER_PROOF = 6, ///< Storage-role only: immutable proof of its accepted peer.
    TU_STORAGE_LAYOUT_VIEW =
        7, ///< PROBE-only, immutable table-byte FD; no content or commit rights.
    TU_STORAGE_NARROW_UUID = 8, ///< Derive a full partition data grant by filesystem UUID.
    TU_STORAGE_NARROW_LABEL = 9, ///< Same grant by filesystem label.
    TU_STORAGE_NARROW_PARTUUID = 10, ///< Same grant by GPT or MBR partition identifier.
    /** Signed storage broker only. Derive a one-use mount ticket for the
     * exact accepted foreground peer. handle is its requester proof, device
     * the removable partition ID, flags READ or READ|WRITE. For removal,
     * pass zero flags and the expected mount attachment identity in first. */
    TU_STORAGE_AUTHORIZE_MEDIA = 11
};

/** Fixed v1 input. Unused scalars are zero; handle=-1 for OPEN. IDs match the
 * native block inventory. partition=0 selects the whole disk; otherwise a checked
 * one-based table slot. first/sectors are relative to that selected source.
 * OPEN/NARROW require explicit nonempty extents and slot masks (two 64-bit words,
 * bit zero is partition slot 1). Layout rights require whole-device selection.
 * OPEN is root/unconfined ordinary-process or init only. All returned FDs are
 * CLOEXEC. Native edits cannot overwrite boot code and do not promise crash
 * atomicity. Mandatory rights and backing checks apply equally to compatibility
 * descriptors and SCM_RIGHTS recipients.
 * NARROW_UUID, NARROW_LABEL and NARROW_PARTUUID use partition as the byte
 * count and slots as the raw identifier in display order, zero-padded. Use
 * 16 bytes for ext or GPT, 4 for FAT serials, 5 for an MBR signature and
 * partition number, or 1..16 non-NUL bytes for a filesystem label. first
 * and sectors must be zero. The parent must cover a whole device with PROBE
 * and DELEGATE. The returned handle retains the observed layout generation. */
struct tunix_storage_request {
    uint32_t version, size, operation, flags;
    int32_t handle;
    uint32_t rights;
    uint64_t device;
    uint32_t partition, reserved;
    uint64_t first, sectors, slots[2];
};

/** Snapshot header followed by count tunix_storage_partition records. The
 * revision field fingerprints the layout and never grants authority.
 * table_error is zero for valid tables, ENOENT for blank media. Unsupported or
 * corrupt layouts fail rather than being silently treated as empty. */
struct tunix_storage_info {
    uint32_t version, size;
    uint64_t device, sectors;
    uint32_t sector_bytes, count, format, table_error; ///< format: 0 blank, 1 MBR, 2 GPT.
    uint8_t revision[32];
};

struct tunix_storage_partition {
    uint64_t first, sectors, attributes;
    uint32_t number, mbr_type;
    uint8_t type_guid[16], unique_guid[16];
};

/** Geometry query on raw data/edit descriptors. Edit reads expose only the
 * captured canonical table windows, not partition contents. Outside reads and
 * writes fail with EACCES; edits stay private until COMMIT. */
#define TUNIX_STORAGE_GEOMETRY 0x54556001u
#define TU_STORAGE_GEOMETRY_LAYOUT 0x10000u

struct tunix_storage_geometry {
    uint32_t version, size, sector_bytes, flags;
    uint64_t device, sectors;
};

/** Kernel-made, transferable leaf proof. Holds values only, with no endpoint,
 * process or table reference cycle. Only the active storage role can create it
 * from one of its accepted endpoints. user-srv additionally matches the broker's
 * delegated connection incarnation/image. Possession alone cannot authenticate. */
#define TUNIX_STORAGE_REQUESTER 0x54556002u

struct tunix_storage_requester {
    uint32_t version, size;
    uint64_t provider, image;
    struct tunix_login_peer requester;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_storage_requester) == 152);
static_assert(sizeof(tunix_storage_request) == 72);
static_assert(sizeof(tunix_storage_info) == 72);
static_assert(sizeof(tunix_storage_partition) == 64);
static_assert(sizeof(tunix_storage_geometry) == 32);
extern "C" {
#endif
/** OPEN/NARROW/INSPECT/IO/EDIT/VIEW/PROOF return a new FD; COMMIT returns zero. Failures
 * return -1/errno. EBUSY before commit has no disk effects and permits explicit
 * retry; stale proposals require a fresh session. IO errors after writing may
 * have partial effects, and retain uncertain backing rather than authorize reuse. */
int tunix_storage_control(const struct tunix_storage_request*);
#ifdef __cplusplus
}
#endif
