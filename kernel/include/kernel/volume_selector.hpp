// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/block_device.hpp>
#include <kernel/partition.hpp>

namespace kernel::storage {
/// A probe result describes a specific table generation. Recheck it under
/// Administration before granting raw I/O or publishing a filesystem.
struct Volume {
    const block::Device* device = nullptr;
    unsigned partition = 0;
    uint64_t generation = 0; ///< Captured inside media admission; slot names cannot retarget.

    unsigned disk = 0;
    uint64_t first = 0, sectors = 0;
    bool gpt = false;

    bool same(const Volume& b) const {
        return device == b.device && partition == b.partition && generation == b.generation;
    }
};

/// Use one decoder for boot, mount selection and devfs aliases. A blank
/// field is unavailable. An identifier never proves filesystem validity.
struct Labels {
    char uuid[37]{}, label[17]{};
    uint8_t filesystem = 0; ///< TU_DEV_FS_* from the same identity probe.
};

/// Format a validated GPT GUID or MBR signature-slot pair without further disk reads.
void partition_id(const partition::Catalog&, const partition::Entry&, char (&out)[37]);
/// Inspect an extent in thread context. Unknown formats give empty labels,
/// a required read failure gives -EIO.
long filesystem_id(const partition::Reader&, const partition::Extent&, Labels&);
void volume_name(char* out, unsigned disk, unsigned partition);
long resolve_volume(const char* source, Volume& result, const Volume* scope = nullptr);
}
