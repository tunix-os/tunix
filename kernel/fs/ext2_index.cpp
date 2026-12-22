// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#if !__STDC_HOSTED__
#include <kernel/storage_profile.hpp>
#endif
#include <kernel/ext2.hpp>

namespace kernel::ext2 {
void Volume::invalidate_indexes() {
    if (staged_indexes_ && !staged_indexes_live_)
        return;
    staged_indexes_live_ = false;
    if (work_)
        for (auto& proof : staged_indexes_ ? *staged_indexes_ : work_->validated)
            __atomic_store_n(&proof, uint64_t(0), __ATOMIC_RELEASE);
}

// Structural mutation holds exclusive lifecycle admission: no committed-view
// validator can republish an old proof after this withdrawal. Unrelated regular
// file writes never touch this cache. Colliding directories may evict each other,
// but cannot borrow another inode's proof. Inode reuse passes through withdrawal.
void Volume::invalidate_directory(uint32_t inode) {
    auto& slot = work_->validated[inode % Workspace::proof_slots];
    auto identity = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
    while (uint32_t(identity >> 32) == inode && identity &&
           !__atomic_compare_exchange_n(&slot, &identity, uint64_t(0), false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
    }
}

long Volume::index_cursor(const Inode& directory, htree::Cursor& tree) const {
    if ((directory.mode & TU_S_IFMT) != TU_S_IFDIR || !(compat_ & 0x20) || !directory.size ||
        directory.size > max_directory_size(directory) || directory.size % block_bytes_)
        return -TU_EIO;

    struct Context {
        const Volume* volume;
        const Inode* inode;
    } context{this, &directory};

    // Cursor readers are rebound by each caller before later traversal. Its
    // checked root/node copies survive this short stack context.
    htree::Reader reader{&context, [](void* p, uint32_t block, uint8_t* out) {
                             const auto& c = *static_cast<Context*>(p);
                             return c.volume->read(*c.inode,
                                                   uint64_t(block) * c.volume->block_bytes(), out,
                                                   c.volume->block_bytes());
                         }};
    if (auto e = tree.open(reader, block_bytes_, unsigned(directory.size / block_bytes_),
                           directory.number, unsigned_hash_,
                           checksums_.enabled ? ext4::index_tail : 0, incompat_ & ext4::large_dir))
        return e;
    // Block count fits in 28 bits even for LARGE_DIR. Byte sizes can exceed 4 GiB.
    const uint64_t identity = uint64_t(directory.number) << 32 | tree.blocks;
    auto& proofs = staged_indexes_ ? *staged_indexes_ : work_->validated;
    auto& slot = proofs[directory.number % Workspace::proof_slots];
    if (__atomic_load_n(&slot, __ATOMIC_ACQUIRE) != identity) {
        // Authoritative imports must cover every leaf exactly once. Our
        // own split/merge-free edits preserve coverage and hash order by
        // construction. Their proof travels with the committed inode, never
        // through an uncommitted update to the shared validation cache.
        if (!directory.index_proven)
            if (auto e = validate_index(directory, tree))
                return e;
        __atomic_store_n(&slot, identity, __ATOMIC_RELEASE);
        if (staged_indexes_)
            staged_indexes_live_ = true;
    }
    tree.io = {}; // Never return a pointer to the temporary read context.
    return 0;
}

long Volume::validate_index(const Inode&, htree::Cursor& tree) const {
    using namespace htree;

    // The bitmap is charged to the checked tree extent. Small directories use a
    // stack word, while a large tree allocates one bit per logical block.
    struct Seen {
        uint8_t local[8]{};
        uint8_t* bytes = local;

        ~Seen() {
            if (bytes != local)
                detail::deallocate(bytes);
        }
    } seen;

    const size_t bytes = (size_t(tree.blocks) + 7) / 8;
    if (bytes > sizeof(seen.local)) {
        seen.bytes = static_cast<uint8_t*>(detail::allocate(bytes, alignof(uint8_t)));
        if (!seen.bytes)
            return -TU_ENOMEM;
        __builtin_memset(seen.bytes, 0, bytes);
    }
    unsigned visited = 0;
    auto mark = [&](uint32_t block) {
        if (block >= tree.blocks || (seen.bytes[block / 8] & (1u << (block % 8))))
            return false;
        seen.bytes[block / 8] |= 1u << (block % 8);
        ++visited;
        return true;
    };
    if (!mark(0) || u32(tree.root.data + 12) > inodes_)
        return -TU_EIO;
    if (auto e = tree.first())
        return e;
    uint8_t leaf[4096];
    for (;;) {
        for (unsigned level = tree.level; level && !tree.positions[level]; --level)
            if (!mark(tree.location(level)))
                return -TU_EIO;
        const auto block = tree.block(), lower = tree.key() & ~1u;
        if (!mark(block))
            return -TU_EIO;
        if (auto e = tree.io.read(tree.io.context, block, leaf))
            return e;
        const auto more = tree.next();
        if (more < 0)
            return more;
        const auto upper = more ? tree.key() : UINT32_MAX;
        for (unsigned at = 0; at < leaf_bytes();) {
            if (leaf_bytes() - at < 8)
                return -TU_EIO;
            const auto* p = leaf + at;
            const unsigned record = u16(p + 4), length = incompat_ & 2 ? p[6] : u16(p + 6);
            if (record < 8 || (record & 3) || record > leaf_bytes() - at || length > 255 ||
                length > record - 8)
                return -TU_EIO;
            if (u32(p)) {
                if (!length || u32(p) > inodes_ || ((incompat_ & 2) && p[7] > 7) ||
                    (length == 1 && p[8] == '.') || (length == 2 && p[8] == '.' && p[9] == '.'))
                    return -TU_EIO;
                for (unsigned i = 0; i < length; ++i)
                    if (!p[8 + i] || p[8 + i] == '/')
                        return -TU_EIO;
                uint32_t value;
                if (!hash(reinterpret_cast<const char*>(p + 8), length, hash_seed_, tree.version,
                          value) ||
                    value < lower ||
                    (more && (value > (upper & ~1u) || (value == (upper & ~1u) && !(upper & 1)))))
                    return -TU_EIO;
            }
            at += record;
        }
        if (!more)
            break;
    }
    // Every logical block belongs to exactly one node or leaf. Otherwise an
    // indexed lookup could hide duplicate names in an unreferenced leaf.
    return visited == tree.blocks ? 0 : -TU_EIO;
}

namespace {
// Many names share a long prefix. Test the suffix first without ever
// loading past either the directory entry or the caller's string.
bool matches(const uint8_t* bytes, const char* name, unsigned length) {
    while (length >= sizeof(uint64_t)) {
        length -= sizeof(uint64_t);
        uint64_t a, b;
        __builtin_memcpy(&a, bytes + length, sizeof(a));
        __builtin_memcpy(&b, name + length, sizeof(b));
        if (a != b)
            return false;
    }
    while (length) {
        --length;
        if (bytes[length] != uint8_t(name[length]))
            return false;
    }
    return true;
}
}

// A single validated traversal serves lookup and insertion. Moving to the
// last leaf with this hash also leaves the cursor ready for a split. Only a
// rename that already proved absence can skip the name comparison.
long Volume::probe(htree::Cursor& tree, uint32_t value, const char* name, unsigned length,
                   uint8_t* leaf, DirectoryMatch* match, Space* slot) const {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_probe);
#endif
    if (auto e = tree.seek(value))
        return e;
    const unsigned limit = leaf_bytes();
    const unsigned needed = (8 + length + 3) & ~3u;
    for (;;) {
        const auto block = tree.block();
        if (auto e = tree.io.read(tree.io.context, block, leaf))
            return e;
        if (slot)
            *slot = {};
        for (unsigned at = 0; at < limit;) {
            if (limit - at < 8)
                return -TU_EIO;
            const auto* p = leaf + at;
            const unsigned record = htree::u16(p + 4);
            const unsigned size = incompat_ & 2 ? p[6] : htree::u16(p + 6);
            if (record < 8 || (record & 3) || record > limit - at || size > record - 8 ||
                size > 255)
                return -TU_EIO;
            const uint32_t number = htree::u32(p);
            if (match && number && size == length && matches(p + 8, name, length)) {
                if (match->inode)
                    return -TU_EIO;
                match->inode = number;
                match->type = incompat_ & 2 ? p[7] : 0;
                match->offset = uint64_t(block) * block_bytes_ + at;
            }
            if (slot && !slot->bytes) {
                const auto used = number ? (8 + size + 3) & ~3u : 0;
                if (record - used >= needed)
                    *slot = {at, used, record - used};
            }
            at += record;
        }
        if (!match || !tree.continues(value))
            return 0;
        const auto more = tree.next();
        if (more <= 0)
            return more ? more : -TU_EIO;
    }
}

long Volume::indexed_lookup(const Inode& directory, const char* name, DirectoryMatch& output,
                            Vacancy* vacancy) const {
    htree::Cursor tree;
    if (auto e = index_cursor(directory, tree))
        return e;

    struct Context {
        const Volume* volume;
        const Inode* inode;
    } context{this, &directory};

    tree.io = {&context, [](void* p, uint32_t block, uint8_t* out) {
                   const auto& c = *static_cast<Context*>(p);
                   return c.volume->read(*c.inode, uint64_t(block) * c.volume->block_bytes(), out,
                                         c.volume->block_bytes());
               }};
    unsigned length = 0;
    while (length < 256 && name[length])
        ++length;
    if (!length || length == 256)
        return -TU_ENOENT;
    DirectoryMatch match{};
    if ((length == 1 && name[0] == '.') || (length == 2 && name[0] == '.' && name[1] == '.')) {
        match.offset = length == 1 ? 0 : 12;
        match.inode = htree::u32(tree.root.data + match.offset);
        match.type = 2;
    } else {
        uint32_t value;
        if (!htree::hash(name, length, hash_seed_, tree.version, value))
            return -TU_EIO;
        uint8_t leaf[4096];
        Space room;
        if (auto e = probe(tree, value, name, length, leaf, &match, vacancy ? &room : nullptr))
            return e;
        if (!match.inode && vacancy && room.bytes)
            vacancy->offset_ = uint64_t(tree.block()) * block_bytes_ + room.offset;
    }
    if (!match.inode)
        return -TU_ENOENT;
    output = match;
    return 0;
}
}
