// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_catalog.hpp>
#include <kernel/owned_array.hpp>

namespace kernel::block {
struct Device;
}

namespace kernel::user {
struct Process;
}

namespace kernel::devtree {
/// Boot after PCI discovery. Fails if the full inventory cannot be indexed.
bool initialize();
/// Copy a single live observation under the catalog lock. Callers still
/// recheck the device generation before admission to any active operation.
bool lookup(uint64_t id, tunix_device_record&);
/// Look up a one-based PCI inventory record. Zero denotes an unknown parent.
uint64_t pci_id(uint64_t record);
/// Publish the default executable only after the provider has enrolled the device.
void candidate(uint64_t record, const char* path);
/// Grant owner, with teardown excluded. Path identifies the admitted image.
void bind(uint64_t record, const char* path);
/// Failed retirement reports a fault without clearing the retained binding.
void unbind(uint64_t record, bool failed);

/// Thread context. Return a fresh ID or zero for an invalid parent, duplicate
/// registration or exhausted sequence. The owner must retain the entry until removal.
uint64_t add(Entry&, const tunix_device_record&);
/// Replace flags and report the transition only when the flags changed.
void change(Entry&, unsigned flags, unsigned action);
/// Detach before freeing or reusing the owner's storage. Idempotent.
void remove(Entry&);

struct VolumeSet;

/// Disk registration is permanent but every media change retires the
/// corresponding partition entries. USB removal cannot wait on its own I/O.
struct DiskEntry : Entry {
    VolumeSet* volumes = nullptr; ///< Published partitions, protected by the catalog lock.
    unsigned writers = 0;         ///< Raw writable file descriptions, independent of dup aliases.
};

/// Stable registration for a zero-based disk ordinal, or null if absent.
DiskEntry* disk_entry(unsigned index);
/// Called after publication into the append-only block registry.
void disk_added(DiskEntry&, const block::Device&);
/// Withdraw one writable partition or the entire disk (number zero). Close
/// once per file description. The last writer permits a rescan of retired slots.
void raw_writer(const block::Device&, bool opening, unsigned partition = 0);
/// Retire children and make open metadata handles stale on physical removal.
void disk_removed(const block::Device&);
/// Invalidate at the layout mutation boundary, even if a later write fails.
void media_changed(const block::Device&);
/// Tell watchers to refresh their own namespace. The ID and layout are unchanged.
void mount_changed(const block::Device&, unsigned partition);

/// Syscall and service lifecycle. Authorization belongs to the active image.
long control(uintptr_t);
void activate(user::Process&);
void retire(user::Process&);

/// Read only the latest committed preference. Empty means use the provider
/// default. Caller must still authenticate the selected image and exact device.
void driver_choice(uint64_t pci_record, char (&choice)[64]);
}
