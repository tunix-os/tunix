// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/credentials.hpp>
#include <stddef.h>

namespace kernel::security {
// Linux-compatible POSIX.1e draft ACL semantics. Parsed once before inode
// publication; authorization needs no I/O, allocation or borrowed disk pointers.
struct PosixAcl {
    using Entry = tunix_acl_entry;
    static constexpr unsigned maximum_entries = TU_ACL_VECTOR_MAX;
    static_assert(sizeof(Entry) == 8);

    PosixAcl() = default;
    PosixAcl(const PosixAcl&);
    PosixAcl& operator=(const PosixAcl&);
    ~PosixAcl();

    unsigned count = 0;
    const Entry* entries() const;

    /// Replace storage for a new decode. A failed allocation preserves the old ACL.
    Entry* prepare(unsigned count);
    /// Writable entries after copy-on-write. A shared ACL remains immutable.
    Entry* edit();

    // ext2 uses version 1 with short base entries and full named entries, unlike
    // the generic Linux userspace xattr representation (version 2).
    static long decode_ext2(const void*, size_t, PosixAcl&);
    bool valid() const;
    long encode_ext2(void*, size_t) const;
    uint32_t mode(uint32_t original) const;
    long chmod(uint32_t mode);
    long inherit(uint32_t requested_mode);
    static PosixAcl from_mode(uint32_t);
    bool matches_mode(uint32_t mode) const;
    bool allows(const Credentials&, uint32_t mode, uint32_t uid, uint32_t gid,
                unsigned requested) const;

private:
    static constexpr unsigned inline_count = 4; // Mode plus the optional class mask.
    struct Block;
    Block* backing_ = nullptr;
    Entry inline_[inline_count]{};

    void release();
    Entry* storage();
};
}
