#include <kernel/ext2.hpp>

namespace kernel::ext2 {
void Volume::invalidate_indexes() {
    if (staged_indexes_ && !staged_indexes_live_)
        return;
    staged_indexes_live_ = false;
    if (work_)
        for (unsigned i = 0; i < 64; ++i)
            __atomic_store_n(&(staged_indexes_ ? staged_indexes_ : work_->validated)[i],
                             uint64_t(0), __ATOMIC_RELEASE);
}

// Structural mutation holds exclusive lifecycle admission: no committed-view
// validator can republish an old proof after this withdrawal. Unrelated regular
// file writes never touch this cache. Colliding directories may evict each other,
// but cannot borrow another inode's proof. Inode reuse passes through withdrawal.
void Volume::invalidate_directory(uint32_t inode) {
    auto& slot = work_->validated[inode % 64];
    auto identity = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
    while (uint32_t(identity >> 32) == inode && identity &&
           !__atomic_compare_exchange_n(&slot, &identity, uint64_t(0), false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
    }
}

long Volume::index_cursor(const Inode& directory, htree::Cursor& tree) const {
    if ((directory.mode & TU_S_IFMT) != TU_S_IFDIR || !(compat_ & 0x20) || !directory.size ||
        directory.size > max_directory_size() || directory.size % block_bytes_)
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
                           directory.number, unsigned_hash_))
        return e;
    // Size distinguishes retained inode snapshots from a later grown directory.
    const uint64_t identity = uint64_t(directory.number) << 32 | uint32_t(directory.size);
    auto& slot = (staged_indexes_ ? staged_indexes_ : work_->validated)[directory.number % 64];
    if (__atomic_load_n(&slot, __ATOMIC_ACQUIRE) != identity) {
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
        if (tree.level && !tree.n && !mark(tree.root.block(tree.r)))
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
        for (unsigned at = 0; at < block_bytes_;) {
            if (block_bytes_ - at < 8)
                return -TU_EIO;
            const auto* p = leaf + at;
            const unsigned record = u16(p + 4), length = incompat_ & 2 ? p[6] : u16(p + 6);
            if (block_bytes_ - at < 8 || record < 8 || (record & 3) || record > block_bytes_ - at ||
                length > 255 || length > record - 8)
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

long Volume::indexed_lookup(const Inode& directory, const char* name,
                            DirectoryMatch& output) const {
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
    uint32_t found = 0;
    uint8_t type = 0;
    uint64_t offset = 0;
    if ((length == 1 && name[0] == '.') || (length == 2 && name[0] == '.' && name[1] == '.')) {
        found = htree::u32(tree.root.data + (length == 1 ? 0 : 12));
        type = 2;
        offset = length == 1 ? 0 : 12;
    } else {
        uint32_t value;
        if (!htree::hash(name, length, hash_seed_, tree.version, value))
            return -TU_EIO;
        if (auto e = tree.seek(value))
            return e;
        uint8_t leaf[4096];
        for (;;) {
            if (auto e = tree.io.read(tree.io.context, tree.block(), leaf))
                return e;
            for (unsigned at = 0; at < block_bytes_;) {
                if (block_bytes_ - at < 8)
                    return -TU_EIO;
                const auto* p = leaf + at;
                const unsigned record = htree::u16(p + 4),
                               size = incompat_ & 2 ? p[6] : htree::u16(p + 6);
                // Structure was checked for this immutable/staged revision.
                if (record < 8 || record > block_bytes_ - at)
                    return -TU_EIO;
                bool equal = size == length;
                for (unsigned i = 0; equal && i < length; ++i)
                    equal = p[8 + i] == uint8_t(name[i]);
                if (htree::u32(p) && equal) {
                    if (found)
                        return -TU_EIO;
                    found = htree::u32(p);
                    type = incompat_ & 2 ? p[7] : 0;
                    offset = uint64_t(tree.block()) * block_bytes_ + at;
                }
                at += record;
            }
            const auto more = tree.next();
            if (more < 0)
                return more;
            if (!more || (tree.key() & ~1u) != value)
                break;
        }
    }
    if (!found)
        return -TU_ENOENT;
    output = {found, type, offset};
    return 0;
}
}
