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
