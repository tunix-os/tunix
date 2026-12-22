// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block.hpp>
#include <kernel/storage_layout.hpp>
#include <kernel/fortuna.hpp>
#include <tunix/abi.h>

namespace kernel::storage {
namespace {
uint32_t u32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

uint64_t u64(const uint8_t* p) {
    return u32(p) | uint64_t(u32(p + 4)) << 32;
}

bool equal(const void* a, const void* b, size_t bytes) {
    const auto* left = static_cast<const uint8_t*>(a);
    const auto* right = static_cast<const uint8_t*>(b);
    for (size_t i = 0; i < bytes; ++i)
        if (left[i] != right[i])
            return false;
    return true;
}

const partition::Entry* entry(const partition::Catalog& catalog, unsigned slot) {
    for (unsigned i = 0; i < catalog.count; ++i)
        if (catalog.entries[i].number == slot)
            return &catalog.entries[i];
    return nullptr;
}

long parser_error(partition::Error error) {
    return error == partition::Error::no_memory     ? -TU_ENOMEM
           : error == partition::Error::io          ? -TU_ENOTSUP
           : error == partition::Error::unsupported ? -TU_ENOTSUP
                                                    : -TU_EINVAL;
}
}

bool Scope::contains(uint64_t start, uint64_t count) const {
    return start >= first && start - first <= sectors && count <= sectors - (start - first);
}

bool Scope::permits(unsigned slot) const {
    return slot && slot <= 128 && (slots[(slot - 1) / 64] & (uint64_t(1) << ((slot - 1) % 64)));
}

bool Scope::narrows(const Scope& child) const {
    return !(child.rights & ~rights) && contains(child.first, child.sectors) &&
           !(child.slots[0] & ~slots[0]) && !(child.slots[1] & ~slots[1]);
}

bool Layout::translate(uint64_t offset, size_t bytes, size_t& at) const {
    if (!sector_)
        return false;
    if (offset <= head_ && bytes <= head_ - offset) {
        at = size_t(offset);
        return true;
    }
    const uint64_t tail = sectors_ * sector_ - tail_bytes();
    if (offset >= tail && offset - tail <= tail_bytes() &&
        bytes <= tail_bytes() - (offset - tail)) {
        at = head_ + size_t(offset - tail);
        return true;
    }
    return false;
}

long Layout::read(uint64_t offset, void* output, size_t bytes) const {
    size_t at;
    if (!translate(offset, bytes, at))
        return -TU_EACCES;
    __builtin_memcpy(output, proposed_ + at, bytes);
    return 0;
}

long Layout::read_metadata(uint64_t offset, void* output, size_t bytes) const {
    size_t at;
    if (!translate(offset, bytes, at))
        return -TU_EACCES;
    const bool was_gpt = !blank_ && catalog_.format == partition::Format::gpt;
    auto* target = static_cast<uint8_t*>(output);
    for (size_t i = 0; i < bytes; ++i) {
        const size_t index = at + i;
        // Writing a protective MBR must not reveal captured data before a new
        // GPT has been admitted. Only original metadata or bytes explicitly
        // supplied by this editor can be returned to the external caller.
        target[i] = was_gpt || offset + i < sector_ || (written_[index / 8] & (1u << (index % 8)))
                        ? proposed_[index]
                        : 0;
    }
    return 0;
}

long Layout::write(uint64_t offset, const void* input, size_t bytes) {
    size_t at;
    if (!translate(offset, bytes, at))
        return -TU_EACCES;
    __builtin_memcpy(proposed_ + at, input, bytes);
    for (size_t i = at; i < at + bytes; ++i)
        written_[i / 8] |= uint8_t(1u << (i % 8));
    return 0;
}

partition::Reader Layout::reader() const {
    return {const_cast<Layout*>(this), sectors_, sector_,
            [](void* context, uint64_t offset, void* output, size_t bytes) {
                return !static_cast<Layout*>(context)->read(offset, output, bytes);
            }};
}

long Layout::capture(const partition::Reader& source, partition::Workspace& work) {
    sector_ = 0;
    if (!source.read || !block::supported_sector_bytes(source.sector_bytes) ||
        source.sectors > uint64_t(INT64_MAX) / source.sector_bytes)
        return -TU_ENOTSUP;
    const size_t head = 16384 + 2 * source.sector_bytes;
    const size_t tail = 16384 + source.sector_bytes;
    if (source.sectors * source.sector_bytes < head + tail)
        return -TU_ENOTSUP;
    if (!source.read(source.context, 0, original_, head) ||
        !source.read(source.context, source.sectors * source.sector_bytes - tail, original_ + head,
                     tail))
        return -TU_EIO;
    head_ = head;
    used_ = head + tail;
    sectors_ = source.sectors;
    sector_ = source.sector_bytes;
    __builtin_memcpy(proposed_, original_, used_);
    __builtin_memset(written_, 0, sizeof(written_));
    // Scratch is off-stack even on admission paths; the caller charges Layout
    // plus this bounded workspace before entering any medium/cache callback.
    catalog_ = {};
    const auto error = partition::discover(reader(), work, catalog_);
    blank_ = error == partition::Error::absent;
    if (error != partition::Error::none && !blank_) {
        sector_ = 0;
        return parser_error(error);
    }
    if (blank_)
        catalog_ = {};
    if (!blank_ && catalog_.format == partition::Format::gpt &&
        (u64(original_ + sector_ + 72) != 2 || u32(original_ + sector_ + 80) != 128 ||
         u64(original_ + used_ - sector_ + 72) != sectors_ - 1 - 16384 / sector_)) {
        sector_ = 0;
        return -TU_ENOTSUP;
    }
    return 0;
}

bool Layout::same(const Layout& other) const {
    return sector_ && sector_ == other.sector_ && sectors_ == other.sectors_ &&
           used_ == other.used_ && equal(original_, other.original_, used_);
}

void Layout::digest(uint8_t output[32]) const {
    crypto::Sha256 hash;
    hash.init();
    hash.update(&sectors_, sizeof(sectors_));
    hash.update(&sector_, sizeof(sector_));
    // MBR data may begin before the GPT reservation window. Such contents are
    // not layout identity: only a GPT table hashes both complete windows.
    hash.update(original_, !blank_ && catalog_.format == partition::Format::gpt ? used_ : 512);
    hash.finish(output);
}

long Layout::validate(const Scope& scope, partition::Workspace& work,
                      partition::Catalog& output) const {
    if (!sector_ || !(scope.rights & TU_STORAGE_LAYOUT) || !scope.sectors)
        return -TU_EPERM;
    auto& candidate = output;
    const auto error = partition::discover(reader(), work, candidate);
    if (error != partition::Error::none)
        return parser_error(error);
    const bool gpt = candidate.format == partition::Format::gpt;
    const bool was_gpt = !blank_ && catalog_.format == partition::Format::gpt;
    const bool conversion = blank_ || gpt != was_gpt;
    const bool metadata = scope.rights & TU_STORAGE_LAYOUT_META;
    if (!equal(original_, proposed_, 440) ||
        (!metadata && (conversion || !equal(original_ + 440, proposed_ + 440, 6))))
        return -TU_EPERM; // No grant includes boot-code writes.
    if (gpt && (u64(proposed_ + sector_ + 72) != 2 || u32(proposed_ + sector_ + 80) != 128 ||
                u64(proposed_ + used_ - sector_ + 72) != sectors_ - 1 - 16384 / sector_))
        return -TU_ENOTSUP;
    if (gpt && !metadata &&
        (!equal(original_, proposed_, sector_) ||
         !equal(original_ + sector_ + 56, proposed_ + sector_ + 56, 16)))
        return -TU_EPERM;
    // Bytes after the legacy table in a 4-KiB sector are not GPT headers.
    if (sector_ > 512 && !equal(original_ + 512, proposed_ + 512, sector_ - 512))
        return -TU_EPERM;
    if (!gpt) {
        // Only an existing GPT owns these extra windows as metadata. For MBR
        // they can contain partition data: even writing zeros needs raw authority.
        // GPT removal may clear its formerly reserved regions.
        for (size_t i = sector_; i < used_; ++i)
            if (proposed_[i] != original_[i] && (proposed_[i] || !metadata || !was_gpt))
                return -TU_EPERM;
    }
    for (unsigned slot = 1; slot <= 128; ++slot) {
        const auto* old = blank_ ? nullptr : entry(catalog_, slot);
        const auto* next = entry(candidate, slot);
        bool changed;
        if (conversion)
            changed = old || next;
        else if (gpt)
            changed = !equal(original_ + 2 * sector_ + (slot - 1) * 128,
                             proposed_ + 2 * sector_ + (slot - 1) * 128, 128);
        else
            changed = slot <= 4 && !equal(original_ + 446 + (slot - 1) * 16,
                                          proposed_ + 446 + (slot - 1) * 16, 16);
        if (changed &&
            (!scope.permits(slot) || (old && !scope.contains(old->first, old->sectors)) ||
             (next && !scope.contains(next->first, next->sectors))))
            return -TU_EPERM;
    }
    return 0;
}
}
