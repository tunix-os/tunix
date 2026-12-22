// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/owned_array.hpp>
#include <stddef.h>
#include <stdint.h>

namespace kernel::file_pages {
struct WritePage;
}

namespace kernel::partition {
enum class Format { mbr, gpt };
enum class Error { none, invalid, absent, unsupported, corrupt, range, io, no_memory };

// Checked byte transport. The caller keeps geometry and media contents stable
// throughout discovery; neither a table nor a GUID grants device authority.
struct Reader {
    void* context;
    uint64_t sectors;
    uint32_t sector_bytes;
    bool (*read)(void*, uint64_t byte_offset, void*, size_t);
};

// Kernel-only coherent mutable byte transport. The caller owns media admission.
struct Writer {
    Reader reader;
    void* context;
    long (*write)(void*, uint64_t, const void*, size_t);
    long (*sync)(void*);
    void (*poison)(void*, long);
    // Optional paired publication gate. Preparation/staging precedes begin;
    // end enables writeback, then sync provides durability. No nested edits.
    long (*begin_edit)(void*, unsigned pages) = nullptr;
    void (*end_edit)(void*) = nullptr;
    bool defer_data =
        false; ///< Permit buffered overwrites; alone this keeps structural metadata synchronous.
    void (*checkpoint)(void*) = nullptr; ///< Scheduling point after a published reclaim batch.
    /// Opt-in buffered structural edits. The filesystem must synchronize all
    /// allocation/reachability dependencies before acknowledging explicit sync.
    bool defer_metadata = false;
    /** Optional regular-file publication. Prepare reserves canonical ownership
     * without exposing replacement bytes; publish runs inside begin/end_edit.
     * finish releases preparation on success or failure, outside publication.
     * The complete private page array stays alive through finish. */
    long (*prepare_pages)(void*, const file_pages::WritePage*, unsigned) = nullptr;
    long (*publish_pages)(void*) = nullptr;
    void (*finish_pages)(void*) = nullptr;
};

struct Entry {
    uint64_t first, sectors;
    uint64_t attributes;
    uint32_t number; // Original one-based on-disk slot; holes are preserved.
    uint8_t mbr_type;
    uint8_t type_guid[16], unique_guid[16]; // Exact on-disk byte order.
};

struct Catalog {
    Format format;
    unsigned count;
    uint8_t disk_guid[16];
    uint64_t first_data, end_data; ///< Sectors between GPT metadata, end exclusive.
    uint32_t gpt_checksum;         ///< Validated checksum of the complete entry array.
    uint32_t mbr_signature;        ///< Disk signature from the MBR that provided these entries.
    OwnedArray<Entry> entries;
};

// Caller-owned scratch, not a large kernel stack allocation. Discovery builds
// here and publishes output only after every entry and both GPT copies validate.
struct Workspace {
    Catalog candidate;
    uint8_t primary[4096], backup[4096];
};

// Image mode bounds both GPT copies and every partition by the extent of a
// complete raw image recorded in its protective MBR. Partition editors always
// use the physical disk geometry.
enum class GeometryPolicy { whole_disk, raw_image };
Error discover(const Reader&, Workspace&, Catalog& output,
               GeometryPolicy = GeometryPolicy::whole_disk);

// Checked byte extent shared by cached views and host tests. Output is unchanged
// on failure. An empty read is allowed exactly at EOF, never beyond it.
struct Extent {
    uint64_t offset, bytes;
};

Error extent(const Reader&, const Entry&, Extent& output);
bool translate(const Extent&, uint64_t offset, size_t bytes, uint64_t& absolute);
}
