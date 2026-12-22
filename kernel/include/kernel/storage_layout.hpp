// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/partition.hpp>
#include <tunix/storage.h>

namespace kernel::storage {
/** Pure attenuation policy shared by admission and proposal validation.
 * Sector arithmetic is checked before conversion to bytes. No IDs, user-supplied
 * structs or hashes substitute for possession of the owning kernel descriptor. */
struct Scope {
    uint32_t rights = 0;
    uint64_t first = 0, sectors = 0, slots[2]{};
    bool contains(uint64_t first, uint64_t sectors) const;
    bool permits(unsigned slot) const;
    bool narrows(const Scope&) const;
};

/** Canonical v1 MBR/GPT layout snapshot/proposal, allocated off the kernel stack.
 * Holds the first 2 sectors + 16-KiB GPT array and the final array/header; nothing
 * in partition data may be published by a validated proposal. GPT edits require standard
 * LBA2 and trailing-array placement, 128 entries, and existing parser checks.
 * Noncanonical existing GPT is refused rather than incompletely snapshotted.
 * @see storage-capabilities.md */
class Layout {
public:
    static constexpr size_t maximum = 32768 + 3 * 4096;
    long capture(const partition::Reader&, partition::Workspace&);
    long read(uint64_t offset, void*, size_t) const;
    /** External table-only read. MBR/blank media expose the first sector and
     * zero-filled GPT reservation windows, never incidental partition contents. */
    long read_metadata(uint64_t offset, void*, size_t) const;
    long write(uint64_t offset, const void*, size_t);
    long validate(const Scope&, partition::Workspace&, partition::Catalog&) const;
    bool same(const Layout&) const;

    bool allows(uint64_t offset, size_t bytes) const {
        size_t at;
        return translate(offset, bytes, at);
    }

    partition::Reader reader() const;
    void digest(uint8_t output[32]) const;

    uint64_t sectors() const {
        return sectors_;
    }

    uint32_t sector_bytes() const {
        return sector_;
    }

    size_t head_bytes() const {
        return head_;
    }

    size_t tail_bytes() const {
        return used_ - head_;
    }

    const uint8_t* proposed() const {
        return proposed_;
    }

    const partition::Catalog& catalog() const {
        return catalog_;
    }

    bool blank() const {
        return blank_;
    }

private:
    uint64_t sectors_ = 0;
    uint32_t sector_ = 0;
    size_t head_ = 0, used_ = 0;
    bool blank_ = false;
    partition::Catalog catalog_{};
    uint8_t original_[maximum]{}, proposed_[maximum]{};
    uint8_t written_[(maximum + 7) / 8]{}; ///< Editor writes only; cannot reveal captured data.
    bool translate(uint64_t, size_t, size_t&) const;
};
}
