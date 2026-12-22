// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/fat32.hpp>

namespace kernel::fat32 {
struct MutationWorkspace {
    struct Page {
        uint32_t number;
        bool dirty;
        uint8_t data[4096];
    } pages[64];

    struct Fresh {
        uint64_t offset;
        uint32_t bytes;
    };

    Fresh fresh[16]{}; ///< Exact data extents; may share a physical page with FAT metadata.
    unsigned fresh_count = 0;
    uint32_t retired[64]{};
    unsigned retired_count = 0;
    unsigned used = 0;
    file_pages::WritePage boundary; ///< Staged bytes and layout of a surviving EOF page.
    /// One candidate per possible directory name plus one guaranteed vacancy.
    uint64_t alias_bits[directory_slots / 64 + 1];
};

// Externally serialized, exclusively owned volume. Prepared changes publish
// together to the coherent cache; errors after publication poison the volume.
class Mutator {
public:
    long open(partition::Writer, MutationWorkspace&);
    long sync();

    uint32_t free_clusters() const {
        return free_;
    }

    long close();

    const Volume& volume() const {
        return volume_;
    }

    /// At most 64 KiB. Growth publishes zeroed clusters durably before data;
    /// the entry can therefore change even when later data staging fails.
    /// Pure overwrites may defer their fence unless synchronous is requested.
    long write(Entry&, uint64_t, const void*, size_t, uint64_t now, bool synchronous = false,
               bool resident_boundary = false);
    /// Keep a resident partial page at the earlier EOF in its canonical frame.
    long truncate(Entry&, uint32_t, uint64_t now, bool resident_boundary = false);
    long create(Entry& parent, const char*, bool directory, uint64_t now, Entry&);
    long unlink(const Entry& parent, Entry&, bool directory, uint64_t now);
    long rename(const Entry& from, Entry& source, Entry& to, const char*, Entry& replaced,
                uint64_t now);
    long drop(Entry&);

private:
    class Edit;
    Volume volume_;
    partition::Writer writer_{};
    MutationWorkspace* work_ = nullptr;
    uint32_t free_ = 0, hint_ = 2;
    uint16_t info_ = 0, backup_info_ = 0;

    struct ChainCursor {
        uint32_t first = 0, index = 0, cluster = 0;
    };

    mutable ChainCursor cursor_{};

    struct ChainProof {
        uint64_t identity = 0;
        uint32_t first = 0, size = 0, count = 0, last = 0;
        bool valid = false;
    } chain_{}; // Validated under the filesystem writer; every FAT edit invalidates it.

    long failure_ = 0;
    bool mounted_ = false, active_ = false, pending_data_ = false;
    long fail(long);
    long read(uint64_t, void*, size_t) const;
    long patch(uint64_t, const void*, size_t);
    long commit(bool durable = true, bool publish_boundary = false);
    long commit_resize(const Entry& old, const Entry& next, bool resident_boundary);
    long fat(uint32_t, uint32_t&) const;
    long set_fat(uint32_t, uint32_t);
    long allocate(uint32_t&);
    long free_cluster(uint32_t);
    long cluster_at(uint32_t, uint32_t, uint32_t&) const;
    long slot(const Entry&, uint32_t, uint64_t&) const;
    long store(const Entry&, uint64_t now);
    long erase(const Entry&);
    long empty(const Entry&) const;
    long add(Entry&, const char*, Entry&, uint64_t now);
    long info();
};
}
