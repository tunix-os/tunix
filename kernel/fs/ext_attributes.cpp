// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext2_mutation.hpp>

// Shared ext2/ext4 EA format. See Linux fs/ext4/xattr.{c,h} for offsets,
// name indexes, record ordering and the two legacy hash rotations.
namespace kernel::ext2 {
namespace {
using namespace htree;
constexpr uint32_t magic = 0xea020000;
constexpr unsigned user_namespace = 1, access_acl = 2, default_acl = 3, security_namespace = 6;

bool file_capability(unsigned index, const uint8_t* name, unsigned length) {
    constexpr char key[] = "capability";
    return index == security_namespace && length == sizeof(key) - 1 &&
           ext4::same_record(name, reinterpret_cast<const uint8_t*>(key), length);
}

constexpr unsigned align4(unsigned n) {
    return (n + 3) & ~3u;
}

template <class Visitor>
long walk(const uint8_t* data, unsigned length, unsigned entry_start, unsigned value_base,
          Visitor& visit) {
    // Inode-body offsets are relative to the first entry; external offsets are
    // relative to the block header. Check one bounded representation for both.
    unsigned offset = entry_start, value_start = length;
    while (offset + 4 <= value_start && u32(data + offset)) {
        if (offset + 16 > value_start)
            return -TU_EIO;
        const auto* e = data + offset;
        const unsigned name = e[0], index = e[1], location = value_base + u16(e + 2);
        const uint32_t size = u32(e + 8);
        const unsigned entry_length = align4(16 + name);
        if (offset + entry_length + 4 > value_start || u32(e + 4) || (location & 3) ||
            location > length || size > length - location || !index)
            return -TU_EIO;
        for (unsigned j = 0; j < name; ++j)
            if (!e[16 + j])
                return -TU_EIO;
        if (size) {
            if (location < value_start)
                value_start = location;
            if (offset + entry_length + 4 > value_start)
                return -TU_EIO;
            // Earlier entries have already passed bounds and length checks.
            for (unsigned prior = entry_start; prior < offset;) {
                const unsigned start = value_base + u16(data + prior + 2);
                const auto previous_size = u32(data + prior + 8);
                if (previous_size && location < start + previous_size && start < location + size &&
                    (start != location || previous_size != size))
                    return -TU_EIO;
                prior += align4(16 + data[prior]);
            }
        }
        if (index == user_namespace && !name)
            return -TU_EIO;
        if (auto error = visit(index, e + 16, name, data + location, size))
            return error;
        offset += entry_length;
    }
    return offset + 4 <= value_start && !u32(data + offset) ? 0 : -TU_EIO;
}

// Preserve i_extra_isize. In particular, offset 128 on an old inode
// with no extension is not a free slot for an EA header.
long body_start(const uint8_t* raw, unsigned bytes, unsigned& start) {
    start = bytes;
    if (bytes <= 128)
        return 0;
    const unsigned extra = u16(raw + 128);
    if ((extra & 3) || extra > bytes - 128)
        return -TU_EIO;
    if (extra)
        start = 128 + extra;
    else if (u32(raw + 128))
        return -TU_EIO;
    return 0;
}

template <class Visitor>
long body(const uint8_t* raw, unsigned bytes, unsigned start, bool enabled, Visitor& visit) {
    if (start + 4 > bytes || !u32(raw + start))
        return 0;
    if (!enabled || u32(raw + start) != magic)
        return -TU_ENOTSUP;
    return walk(raw, bytes, start + 4, start + 4, visit);
}

template <class Visitor>
long external(const ext4::Checksums& checksums, uint64_t block, const uint8_t* data, unsigned bytes,
              Visitor& visit) {
    if (checksums.enabled && checksums.attribute(block, data, bytes) != u32(data + 16))
        return -TU_EIO;
    if (u32(data) != magic || !u32(data + 4) || u32(data + 4) > 1024 || u32(data + 8) != 1)
        return -TU_EIO; // EXT4_XATTR_REFCOUNT_MAX, one-block storage only.
    for (unsigned i = checksums.enabled ? 20 : 16; i < 32; i += 4)
        if (u32(data + i))
            return -TU_ENOTSUP;
    return walk(data, bytes, 32, 0, visit);
}

// Return only user.* through the general-purpose API. ACLs have a
// separate interface with different authority and value encoding.
struct Query {
    const vfs::UserAttribute* request;
    unsigned bytes = 0;
    bool found = false;

    long collect(const uint8_t* name, unsigned length, const uint8_t* value, unsigned size) {
        if (request->operation() == TU_XATTR_LIST) {
            const unsigned next = bytes + request->prefix_bytes + length + 1;
            if (next > TU_XATTR_LIST_MAX)
                return -TU_E2BIG;
            if (request->size) {
                if (next > request->size)
                    return -TU_ERANGE;
                auto* out = request->buffer + bytes;
                __builtin_memcpy(out, request->prefix, request->prefix_bytes);
                __builtin_memcpy(out + request->prefix_bytes, name, length);
                out[request->prefix_bytes + length] = 0;
            }
            bytes = next;
        } else if (request->matches(name, length)) {
            if (found)
                return -TU_EIO;
            if (request->size && size) {
                if (size > request->size)
                    return -TU_ERANGE;
                __builtin_memcpy(request->buffer, value, size);
            }
            found = true;
            bytes = size;
        }
        return 0;
    }
};

struct Attribute {
    const uint8_t* name;
    const uint8_t* value;
    unsigned length, size, index;
    bool in_body;
    const security::PosixAcl* acl = nullptr;

    unsigned space() const {
        return align4(16 + length) + align4(size);
    }
};

// Encode into separate scratch: an error cannot damage the source record.
// Body offsets exclude the magic. Only external entries participate in
// block sharing, which uses the unsigned-name hash in modern Linux.
long pack(uint8_t* out, unsigned bytes, const Attribute* attrs, unsigned count, bool in_body) {
    __builtin_memset(out, 0, bytes);
    const unsigned first = in_body ? 4 : 32;
    unsigned head = first, tail = bytes;
    uint32_t block_hash = 0;
    bool shareable = true;
    auto rotate = [](uint32_t value, unsigned shift) {
        return (value << shift) | (value >> (32 - shift));
    };
    for (unsigned i = 0; i < count; ++i) {
        const auto& a = attrs[i];
        if (a.in_body != in_body)
            continue;
        if (head + a.space() + 4 > tail)
            return -TU_ENOSPC;
        const auto padded = align4(a.size);
        tail -= padded;
        out[head] = a.length;
        out[head + 1] = a.index;
        if (a.size)
            p16(out + head + 2, tail - (in_body ? first : 0));
        p32(out + head + 8, a.size);
        if (a.length)
            __builtin_memcpy(out + head + 16, a.name, a.length);
        if (a.acl) {
            if (const auto encoded = a.acl->encode_ext2(out + tail, a.size); encoded < 0)
                return encoded;
        } else if (a.size)
            __builtin_memcpy(out + tail, a.value, a.size);

        if (!in_body) {
            uint32_t hash = 0;
            for (unsigned n = 0; n < a.length; ++n)
                hash = rotate(hash, 5) ^ a.name[n];
            for (unsigned n = 0; n < padded; n += 4)
                hash = rotate(hash, 16) ^ u32(out + tail + n);
            p32(out + head + 12, hash);
            shareable &= hash != 0;
            block_hash = rotate(block_hash, 16) ^ hash;
        }
        head += align4(16 + a.length);
    }
    if (head != first) {
        p32(out, magic);
        if (!in_body) {
            p32(out + 4, 1);
            p32(out + 8, 1);
            p32(out + 12, shareable ? block_hash : 0);
        }
    }
    return 0;
}
}

long Volume::load_attributes(const uint8_t* raw, Inode& node,
                             const vfs::UserAttribute* request) const {
    unsigned start;
    if (auto error = body_start(raw, inode_bytes_, start))
        return error;
    Query query{request};
    auto visit = [&](unsigned index, const uint8_t* name, unsigned length, const uint8_t* value,
                     unsigned size) -> long {
        if (request)
            return index == user_namespace ? query.collect(name, length, value, size) : 0;
        if (file_capability(index, name, length)) {
            if (node.file_capability)
                return -TU_EIO;
            node.file_capability = true;
        }
        if (index == access_acl || index == default_acl) {
            // Ignoring ACLs stored inside an inode would authorize by mode alone.
            auto& acl = index == access_acl ? node.access : node.defaults;
            if (length || acl.count || (node.mode & TU_S_IFMT) == TU_S_IFLNK ||
                (index == default_acl && (node.mode & TU_S_IFMT) != TU_S_IFDIR))
                return -TU_EIO;
            if (auto error = security::PosixAcl::decode_ext2(value, size, acl))
                return error;
            if (index == access_acl && !acl.matches_mode(node.mode))
                return -TU_EIO;
        }
        return 0;
    };
    if (auto error = body(raw, inode_bytes_, start, compat_ & 8, visit))
        return error;
    if (node.xattr) {
        if (!(compat_ & 8))
            return -TU_EIO;
        if (auto error = allocated(node.xattr))
            return error;
        uint8_t data[4096];
        if (auto error = bytes(node.xattr * block_bytes_, data, block_bytes_))
            return error;
        if (auto error = external(checksums_, node.xattr, data, block_bytes_, visit))
            return error;
    }
    if (request && request->operation() == TU_XATTR_GET && !query.found)
        return -TU_ENODATA;
    return query.bytes;
}

// Like ext4_iomap_xattr_fiemap, prefer the in-inode area if present.
// The result describes storage only. The attribute bytes retain their
// namespace-specific visibility rules.
long Volume::attribute_extent(const Inode& node, vfs::FileExtents& cursor) const {
    uint64_t where;
    size_t bytes;
    if (auto e = inode_storage(node.number, where, bytes))
        return e;
    detail::InodeRecord raw(bytes);
    if (!raw.data)
        return -TU_ENOMEM;
    if (this->bytes(where, raw.data, bytes) || node.generation != u32(raw.data + 100) ||
        !checksums_.check_inode(node.number, raw.data, bytes))
        return -TU_EIO;
    unsigned start;
    if (auto e = body_start(raw.data, bytes, start))
        return e;
    if (start + 4 <= bytes && u32(raw.data + start) == magic) {
        if (cursor.next < bytes - start)
            cursor.append(0, where + start, bytes - start,
                          TU_FIEMAP_EXTENT_DATA_INLINE | TU_FIEMAP_EXTENT_NOT_ALIGNED);
    } else if (node.xattr && cursor.next < block_bytes_) {
        if (auto e = allocated(node.xattr))
            return e;
        cursor.append(0, node.xattr * block_bytes_, block_bytes_, 0);
    }
    cursor.finish(true);
    return 0;
}

long Volume::user_attribute(const Inode& node, const vfs::UserAttribute& request) const {
    if (!(compat_ & 8))
        return -TU_ENOTSUP;
    if (request.changes() || (request.size && !request.buffer))
        return -TU_EINVAL;
    uint64_t where;
    size_t length;
    if (auto error = inode_storage(node.number, where, length))
        return error;
    detail::InodeRecord raw(length);
    if (!raw.data)
        return -TU_ENOMEM;
    // Pinned descriptors also work after unlink. The cached inode still
    // owns the record until the last open reference retires.
    if (bytes(where, raw.data, length) || node.generation != u32(raw.data + 100) ||
        !checksums_.check_inode(node.number, raw.data, length))
        return -TU_EIO;
    auto copy = node;
    return load_attributes(raw.data, copy, &request);
}

// Rewrite only the requested records. In particular a privilege transition
// alone must preserve ACL placement and unrelated security labels.
long Mutator::store_attributes(Inode& node, AttributeEdit edit) {
    const auto* request = edit.user;
    if (!(volume_.compat_ & 8))
        return -TU_ENOTSUP;
    uint64_t inode_offset;
    size_t bytes;
    if (auto error = volume_.inode_storage(node.number, inode_offset, bytes))
        return error;
    auto* raw = work_->publish_buffer;
    auto* old = work_->attribute_old;
    auto* out = work_->attribute_new;
    if (read(inode_offset, raw, bytes))
        return -TU_EIO;
    unsigned start;
    if (auto error = body_start(raw, bytes, start))
        return error;

    // Each entry needs at least its 16-byte header. Reserve up to two
    // additional records for ACL edits. New inodes rarely need allocation.
    struct Scratch {
        Attribute* data = nullptr;

        ~Scratch() {
            detail::deallocate(data);
        }
    } scratch;

    Attribute small[2];
    auto* attrs = small;
    if (node.xattr || (start + 4 <= bytes && u32(raw + start))) {
        const size_t slots = (bytes - start + (node.xattr ? volume_.block_bytes_ : 0)) / 16 + 2;
        scratch.data = static_cast<Attribute*>(
            detail::allocate(slots * sizeof(Attribute), alignof(Attribute)));
        if (!scratch.data)
            return -TU_ENOMEM;
        attrs = scratch.data;
    }

    unsigned count = 0, used = 8; // In-body magic and terminator.
    bool in_body = true, changed_body = false, changed_block = false, found = false;
    auto keep = [&](unsigned index, const uint8_t* name, unsigned length, const uint8_t* value,
                    unsigned size) -> long {
        if (edit.drop_capability && file_capability(index, name, length)) {
            if (!node.file_capability)
                return -TU_EIO;
            node.file_capability = false;
            (in_body ? changed_body : changed_block) = true;
        } else if ((request && index == user_namespace && request->matches(name, length)) ||
                   (edit.acl && (index == access_acl || index == default_acl))) {
            if (request && found)
                return -TU_EIO;
            found = true;
            (in_body ? changed_body : changed_block) = true;
        } else {
            attrs[count] = {name, value, length, size, index, in_body};
            if (in_body)
                used += attrs[count].space();
            ++count;
        }
        return 0;
    };
    if (auto error = body(raw, bytes, start, true, keep))
        return error;
    uint32_t old_refs = 0;
    if (node.xattr) {
        if (auto error = volume_.allocated(node.xattr))
            return error;
        if (read(node.xattr * volume_.block_bytes_, old, volume_.block_bytes_))
            return -TU_EIO;
        in_body = false;
        if (auto error = external(volume_.checksums_, node.xattr, old, volume_.block_bytes_, keep))
            return error;
        old_refs = u32(old + 4);
    }

    if (edit.drop_capability && node.file_capability)
        return -TU_EIO;
    if (request) {
        const bool remove = request->operation() == TU_XATTR_REMOVE;
        if (found && (request->flags & TU_XATTR_CREATE))
            return -TU_EEXIST;
        if (!found && (remove || (request->flags & TU_XATTR_REPLACE)))
            return -TU_ENODATA;
        if (!remove) {
            Attribute add{request->name,           request->buffer, request->length,
                          unsigned(request->size), user_namespace,  false};
            add.in_body = used + add.space() <= bytes - start;
            (add.in_body ? changed_body : changed_block) = true;
            attrs[count++] = add;
        }
    } else if (edit.acl) {
        auto append = [&](const security::PosixAcl& acl, unsigned index) -> long {
            if (acl.count) {
                const auto size = acl.encode_ext2(nullptr, 0);
                if (size < 0)
                    return size;
                attrs[count++] = {nullptr, nullptr, 0, unsigned(size), index, false, &acl};
                changed_block = true;
            }
            return 0;
        };
        if (auto e = append(node.access, access_acl))
            return e;
        if (auto e = append(node.defaults, default_acl))
            return e;
    }
    auto compare = [](const Attribute& a, const Attribute& b) {
        if (a.index != b.index)
            return a.index < b.index ? -1 : 1;
        if (a.length != b.length)
            return a.length < b.length ? -1 : 1;
        for (unsigned i = 0; i < a.length; ++i)
            if (a.name[i] != b.name[i])
                return a.name[i] < b.name[i] ? -1 : 1;
        return 0;
    };
    for (unsigned i = 1; i < count; ++i) {
        auto value = attrs[i];
        unsigned j = i;
        while (j && compare(value, attrs[j - 1]) < 0) {
            attrs[j] = attrs[j - 1];
            --j;
        }
        attrs[j] = value;
    }
    for (unsigned i = 1; i < count; ++i)
        if (!compare(attrs[i - 1], attrs[i]))
            return -TU_EIO;
    if (changed_body) {
        if (auto error = pack(out, bytes - start, attrs, count, true))
            return error;
        if (auto error = patch(inode_offset + start, out, bytes - start))
            return error;
    }
    // A body-only edit need not privatize a shared external block.
    if (!changed_block)
        return 0;
    if (auto error = pack(out, volume_.block_bytes_, attrs, count, false))
        return error;
    const auto previous = node.xattr;
    if (u32(out) == magic) {
        const auto group = inode_group(node.number);
        if (!previous || old_refs != 1) {
            if (auto error = allocate_block(group, node.xattr, true))
                return error;
            if (!previous) {
                if (node.sectors > volume_.sector_limit() - volume_.block_bytes_ / 512)
                    return -TU_EFBIG;
                node.sectors += volume_.block_bytes_ / 512;
            }
        }
        if (volume_.checksums_.enabled)
            p32(out + 16, volume_.checksums_.attribute(node.xattr, out, volume_.block_bytes_));
        if (auto error =
                patch(uint64_t(node.xattr) * volume_.block_bytes_, out, volume_.block_bytes_))
            return error;
    } else {
        node.xattr = 0;
        if (previous) {
            if (node.sectors < volume_.block_bytes_ / 512)
                return -TU_EIO;
            node.sectors -= volume_.block_bytes_ / 512;
        }
    }
    if (previous && previous != node.xattr)
        if (auto error = release_attribute(previous))
            return error;
    return 0;
}

}
