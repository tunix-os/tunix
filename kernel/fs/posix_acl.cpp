// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/posix_acl.hpp>
#include <new>
#if __STDC_HOSTED__
#include <cstdlib>
#else
#include <kernel/heap.hpp>
#endif

namespace kernel::security {
namespace {
constexpr unsigned owner = 1, user = 2, group_owner = 4, group = 8, mask = 16, other = 32;

uint16_t u16(const uint8_t* p) {
    return uint16_t(p[0]) | uint16_t(p[1]) << 8;
}

uint32_t u32(const uint8_t* p) {
    return u16(p) | uint32_t(u16(p + 2)) << 16;
}
}

/** Shared immutable entry storage for ACLs that exceed the inline mode form. */
struct alignas(PosixAcl::Entry) PosixAcl::Block {
    unsigned references = 1;

    Entry* entries() {
        return reinterpret_cast<Entry*>(this + 1);
    }
};

PosixAcl::PosixAcl(const PosixAcl& other) {
    *this = other;
}

PosixAcl& PosixAcl::operator=(const PosixAcl& other) {
    if (this == &other)
        return *this;
    auto* block = other.backing_;
    if (block)
        __atomic_add_fetch(&block->references, 1u, __ATOMIC_RELAXED);
    release();
    count = other.count;
    backing_ = block;
    if (!block)
        for (unsigned i = 0; i < count; ++i)
            inline_[i] = other.inline_[i];
    return *this;
}

PosixAcl::~PosixAcl() {
    release();
}

void PosixAcl::release() {
    auto* block = backing_;
    backing_ = nullptr;
    if (!block || __atomic_sub_fetch(&block->references, 1u, __ATOMIC_ACQ_REL))
        return;
#if __STDC_HOSTED__
    std::free(block);
#else
    memory::deallocate(block);
#endif
}

const PosixAcl::Entry* PosixAcl::entries() const {
    return backing_ ? backing_->entries() : inline_;
}

PosixAcl::Entry* PosixAcl::storage() {
    return backing_ ? backing_->entries() : inline_;
}

PosixAcl::Entry* PosixAcl::prepare(unsigned size) {
    if (size > maximum_entries)
        return nullptr;
    Block* block = nullptr;
    if (size > inline_count) {
        const size_t bytes = sizeof(Block) + size * sizeof(Entry);
#if __STDC_HOSTED__
        auto* region = std::malloc(bytes);
#else
        auto* region = memory::allocate(bytes, alignof(Block));
#endif
        if (!region)
            return nullptr;
        block = new (region) Block{};
    }
    release();
    backing_ = block;
    count = size;
    return storage();
}

PosixAcl::Entry* PosixAcl::edit() {
    if (!backing_ || __atomic_load_n(&backing_->references, __ATOMIC_ACQUIRE) == 1)
        return storage();
    PosixAcl copy;
    auto* output = copy.prepare(count);
    if (!output)
        return nullptr;
    for (unsigned i = 0; i < count; ++i)
        output[i] = entries()[i];
    *this = copy;
    return storage();
}

long PosixAcl::decode_ext2(const void* data, size_t bytes, PosixAcl& output) {
    if (!data || bytes < 4 || bytes > 4 + maximum_entries * sizeof(Entry))
        return -TU_EIO;
    const auto* p = static_cast<const uint8_t*>(data);
    if (u32(p) != 1)
        return -TU_ENOTSUP;

    // The on-disk version uses four-byte base entries and eight-byte named
    // entries. Extended ACLs must include all four base entries.
    const bool extended = bytes > 20;
    const auto body = bytes - (extended ? 20 : 4);
    const unsigned stride = extended ? 8 : 4;
    if (body % stride)
        return -TU_EIO;
    const unsigned count = body / stride + (extended ? 4 : 0);
    if (count < 3 || count > maximum_entries)
        return -TU_EIO;

    PosixAcl candidate;
    auto* decoded = candidate.prepare(count);
    if (!decoded)
        return -TU_ENOMEM;
    size_t offset = 4;
    for (unsigned i = 0; i < count; ++i) {
        if (bytes - offset < 4)
            return -TU_EIO;
        const auto tag = u16(p + offset), permissions = u16(p + offset + 2);
        const bool identified = tag == user || tag == group;
        const unsigned length = identified ? 8 : 4;
        if (bytes - offset < length)
            return -TU_EIO;
        decoded[i] = {identified ? u32(p + offset + 4) : UINT32_MAX, tag, permissions};
        offset += length;
    }
    if (offset != bytes || !candidate.valid())
        return -TU_EIO;
    output = candidate;
    return 0;
}

bool PosixAcl::valid() const {
    if (!count)
        return true;
    if (count < 3 || count > maximum_entries || entries()[0].tag != owner ||
        entries()[count - 1].tag != other)
        return false;
    unsigned previous = 0;
    uint32_t previous_id = 0;
    bool named = false, masked = false, owning_group = false;
    for (unsigned i = 0; i < count; ++i) {
        const auto& e = entries()[i];
        const bool identified = e.tag == user || e.tag == group;
        if (e.permissions > 7 ||
            (e.tag != owner && e.tag != user && e.tag != group_owner && e.tag != group &&
             e.tag != mask && e.tag != other) ||
            e.tag < previous || (e.tag == previous && !identified) ||
            (identified ? e.id == UINT32_MAX || (e.tag == previous && e.id <= previous_id)
                        : e.id != UINT32_MAX))
            return false;
        previous = e.tag;
        previous_id = e.id;
        named |= identified;
        masked |= e.tag == mask;
        owning_group |= e.tag == group_owner;
    }
    return owning_group && (!named || masked);
}

long PosixAcl::encode_ext2(void* output, size_t capacity) const {
    if (!count || !valid())
        return -TU_EINVAL;
    size_t needed = 4;
    for (unsigned i = 0; i < count; ++i)
        needed += entries()[i].tag == user || entries()[i].tag == group ? 8 : 4;
    if (!output)
        return long(needed);
    if (capacity < needed)
        return -TU_ERANGE;
    auto* out = static_cast<uint8_t*>(output);
    auto word = [&](uint32_t v, unsigned bytes) {
        for (unsigned i = 0; i < bytes; ++i)
            *out++ = uint8_t(v >> (8 * i));
    };
    word(1, 4);
    for (unsigned i = 0; i < count; ++i) {
        const auto& e = entries()[i];
        word(e.tag, 2);
        word(e.permissions, 2);
        if (e.tag == user || e.tag == group)
            word(e.id, 4);
    }
    return long(needed);
}

uint32_t PosixAcl::mode(uint32_t original) const {
    if (!count)
        return original;
    uint32_t projected = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto& e = entries()[i];
        if (e.tag == owner)
            projected |= e.permissions << 6;
        if (e.tag == group_owner || e.tag == mask)
            projected = (projected & ~070u) | (e.permissions << 3);
        if (e.tag == other)
            projected |= e.permissions;
    }
    return (original & ~0777u) | projected;
}

long PosixAcl::chmod(uint32_t mode) {
    auto* writable = edit();
    if (!writable)
        return -TU_ENOMEM;
    bool masked = false;
    for (unsigned i = 0; i < count; ++i)
        masked |= entries()[i].tag == mask;
    for (unsigned i = 0; i < count; ++i) {
        auto& e = writable[i];
        if (e.tag == owner)
            e.permissions = (mode >> 6) & 7;
        if (e.tag == mask || (e.tag == group_owner && !masked))
            e.permissions = (mode >> 3) & 7;
        if (e.tag == other)
            e.permissions = mode & 7;
    }
    return 0;
}

long PosixAcl::inherit(uint32_t requested) {
    return chmod(mode(0) & requested); // Named entries survive under the class mask.
}

PosixAcl PosixAcl::from_mode(uint32_t mode) {
    PosixAcl result;
    auto* entries = result.prepare(3);
    entries[0] = {UINT32_MAX, owner, uint16_t((mode >> 6) & 7)};
    entries[1] = {UINT32_MAX, group_owner, uint16_t((mode >> 3) & 7)};
    entries[2] = {UINT32_MAX, other, uint16_t(mode & 7)};
    return result;
}

bool PosixAcl::matches_mode(uint32_t mode) const {
    if (!count)
        return true;
    unsigned projected = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto& entry = entries()[i];
        if (entry.tag == owner)
            projected |= entry.permissions << 6;
        else if (entry.tag == group_owner || entry.tag == mask)
            projected = (projected & ~070u) | entry.permissions << 3;
        else if (entry.tag == other)
            projected |= entry.permissions;
    }
    return projected == (mode & 0777);
}

bool PosixAcl::allows(const Credentials& credentials, uint32_t mode, uint32_t uid, uint32_t gid,
                      unsigned requested) const {
    if (requested & ~7u)
        return false;
    if (!count || credentials.user.effective == 0)
        return credentials.allows(mode, uid, gid, requested);
    unsigned ceiling = 7;
    for (unsigned i = 0; i < count; ++i)
        if (entries()[i].tag == mask)
            ceiling = entries()[i].permissions;
    bool matched_group = false, allowed_group = false;
    for (unsigned i = 0; i < count; ++i) {
        const auto& entry = entries()[i];
        if (entry.tag == owner && credentials.user.effective == uid)
            return (entry.permissions & requested) == requested;
        if (entry.tag == user && credentials.user.effective == entry.id)
            return (entry.permissions & ceiling & requested) == requested;
        if ((entry.tag == group_owner && credentials.member(gid)) ||
            (entry.tag == group && credentials.member(entry.id))) {
            matched_group = true;
            // One matching entry must grant the whole request. Combining read
            // from one group with write from another is not ACL authorization.
            allowed_group |= (entry.permissions & ceiling & requested) == requested;
        }
        if (entry.tag == other)
            return matched_group ? allowed_group : (entry.permissions & requested) == requested;
    }
    return false;
}
}
