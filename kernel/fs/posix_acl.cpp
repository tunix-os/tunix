#include <kernel/posix_acl.hpp>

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

long PosixAcl::decode_ext2(const void* data, size_t bytes, PosixAcl& output) {
    if (!data || bytes < 4)
        return -TU_EIO;
    const auto* p = static_cast<const uint8_t*>(data);
    if (u32(p) != 1)
        return -TU_ENOTSUP;
    PosixAcl candidate;
    unsigned previous = 0;
    uint32_t previous_id = 0;
    bool named = false, has_mask = false, has_group = false;
    for (size_t offset = 4; offset < bytes;) {
        if (bytes - offset < 4 || candidate.count == limit)
            return -TU_EIO;
        const auto tag = u16(p + offset), permissions = u16(p + offset + 2);
        const bool identified = tag == user || tag == group;
        const unsigned length = identified ? 8 : 4;
        if (bytes - offset < length || permissions > 7 ||
            (tag != owner && tag != user && tag != group_owner && tag != group && tag != mask &&
             tag != other) ||
            tag < previous || (tag == previous && !identified) ||
            (!candidate.count && tag != owner))
            return -TU_EIO;
        const auto id = identified ? u32(p + offset + 4) : UINT32_MAX;
        if (identified && (id == UINT32_MAX || (tag == previous && id <= previous_id)))
            return -TU_EIO;
        named |= identified;
        has_mask |= tag == mask;
        has_group |= tag == group_owner;
        candidate.entries[candidate.count++] = {id, tag, permissions};
        previous = tag;
        previous_id = id;
        offset += length;
    }
    if (previous != other || !has_group || (named && !has_mask))
        return -TU_EIO;
    output = candidate;
    return 0;
}

bool PosixAcl::valid() const {
    if (!count)
        return true;
    if (count < 3 || count > limit || entries[0].tag != owner || entries[count - 1].tag != other)
        return false;
    unsigned previous = 0;
    uint32_t previous_id = 0;
    bool named = false, masked = false, owning_group = false;
    for (unsigned i = 0; i < count; ++i) {
        const auto& e = entries[i];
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
        needed += entries[i].tag == user || entries[i].tag == group ? 8 : 4;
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
        const auto& e = entries[i];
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
        const auto& e = entries[i];
        if (e.tag == owner)
            projected |= e.permissions << 6;
        if (e.tag == group_owner || e.tag == mask)
            projected = (projected & ~070u) | (e.permissions << 3);
        if (e.tag == other)
            projected |= e.permissions;
    }
    return (original & ~0777u) | projected;
}

void PosixAcl::chmod(uint32_t mode) {
    bool masked = false;
    for (unsigned i = 0; i < count; ++i)
        masked |= entries[i].tag == mask;
    for (unsigned i = 0; i < count; ++i) {
        auto& e = entries[i];
        if (e.tag == owner)
            e.permissions = (mode >> 6) & 7;
        if (e.tag == mask || (e.tag == group_owner && !masked))
            e.permissions = (mode >> 3) & 7;
        if (e.tag == other)
            e.permissions = mode & 7;
    }
}

void PosixAcl::inherit(uint32_t requested) {
    chmod(mode(0) & requested); // Named entries survive; the class mask bounds them.
}

PosixAcl PosixAcl::from_mode(uint32_t mode) {
    PosixAcl result;
    result.count = 3;
    result.entries[0] = {UINT32_MAX, owner, uint16_t((mode >> 6) & 7)};
    result.entries[1] = {UINT32_MAX, group_owner, uint16_t((mode >> 3) & 7)};
    result.entries[2] = {UINT32_MAX, other, uint16_t(mode & 7)};
    return result;
}

bool PosixAcl::matches_mode(uint32_t mode) const {
    if (!count)
        return true;
    unsigned projected = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto& entry = entries[i];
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
        if (entries[i].tag == mask)
            ceiling = entries[i].permissions;
    bool matched_group = false, allowed_group = false;
    for (unsigned i = 0; i < count; ++i) {
        const auto& entry = entries[i];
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
