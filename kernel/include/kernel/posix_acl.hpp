#pragma once
#include <kernel/credentials.hpp>
#include <stddef.h>

namespace kernel::security {
// Linux-compatible POSIX.1e draft ACL semantics. Parsed once before inode
// publication; authorization needs no I/O, allocation or borrowed disk pointers.
struct PosixAcl {
    static constexpr unsigned limit = 64;

    struct Entry {
        uint32_t id;
        uint16_t tag, permissions;
    };

    unsigned count = 0;
    Entry entries[limit]{};

    // ext2 uses version 1 with short base entries and full named entries, unlike
    // the generic Linux userspace xattr representation (version 2).
    static long decode_ext2(const void*, size_t, PosixAcl&);
    bool valid() const;
    long encode_ext2(void*, size_t) const;
    uint32_t mode(uint32_t original) const;
    void chmod(uint32_t mode);
    void inherit(uint32_t requested_mode);
    static PosixAcl from_mode(uint32_t);
    bool matches_mode(uint32_t mode) const;
    bool allows(const Credentials&, uint32_t mode, uint32_t uid, uint32_t gid,
                unsigned requested) const;
};
}
