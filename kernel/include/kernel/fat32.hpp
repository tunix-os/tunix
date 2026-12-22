// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/file_layout.hpp>
#include <kernel/partition.hpp>

namespace kernel::fat32 {
constexpr unsigned name_limit = 255;
constexpr uint64_t maximum_file_bytes = UINT32_MAX; // 32-bit on-disk file size.
constexpr uint32_t directory_slots = 65536;         // Linux FAT_MAX_DIR_ENTRIES.
constexpr uint32_t directory_bytes = directory_slots * 32;

struct Entry {
    uint64_t identity = 0; // Physical short-entry byte offset + 2; root is 1.
    uint32_t cluster = 0, size = 0;
    uint32_t directory_cluster = 0, short_slot = 0;
    unsigned name_slots = 1;
    bool linked = true; // Transient owner state; an unlinked open file retains its chain.
    uint8_t attributes = 0;
    char name[name_limit + 1]{}, alias[40]{};

    bool directory() const {
        return attributes & 0x10;
    }
};

// Allocation-free reader over stable, bounded partition bytes. Immutable after
// successful open; independent cursors permit concurrent readers. Errors are
// negative tunix errno values. No disk writes or inferred mount authority.
class Volume {
public:
    long open(partition::Reader);
    Entry root() const;

    uint32_t clusters() const {
        return clusters_;
    }

    /// Scan the active FAT once for immutable/read-only allocation statistics.
    long free_clusters(uint32_t&) const;
    long validate(const Entry&, uint32_t& clusters) const;

    // Kernel-owned sequential-read hint, tied to this volume and a validated
    // entry. Callers must not import cursor fields from userspace or media.
    struct ReadCursor {
        uint64_t identity = 0;
        uint32_t cluster = 0, index = 0;
    };

    long layout(const Entry&, uint64_t page, file_pages::Layout&) const;
    long read(const Entry&, uint64_t offset, void*, size_t bytes, ReadCursor* = nullptr) const;
    long lookup(const Entry& directory, const char*, Entry&) const;

    uint32_t cluster_bytes() const {
        return cluster_bytes_;
    }

    struct Cursor {
        uint32_t cluster = 0, within = 0, remaining = 0, slots = 0;
        uint64_t cookie = 0, buffered = UINT64_MAX;
        uint8_t bytes[512]{};
        uint16_t long_name[260]{};
        unsigned expected = 0, units = 0;
        uint8_t checksum = 0;
        bool ended = false;
    };

    long begin(const Entry& directory, Cursor&) const;
    long next(Cursor&, Entry&) const; // 1 entry, 0 end, negative error.
    static bool equal_name(const char*, const char*);

private:
    friend class Mutator;
    partition::Reader reader_{};
    uint64_t bytes_ = 0, fat_ = 0, data_ = 0, fat_bytes_ = 0;
    uint32_t clusters_ = 0, cluster_bytes_ = 0, root_ = 0;
    unsigned fats_ = 0, active_ = 0;
    bool mirrored_ = false;
    long bytes(uint64_t, void*, size_t) const;
    long link(uint32_t cluster, uint32_t& next) const;
    long chain(uint32_t first, uint32_t limit, uint32_t& count) const;
    uint64_t address(uint32_t cluster) const;
};
}
