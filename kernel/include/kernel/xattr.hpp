// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <tunix/xattr.h>

namespace kernel::vfs {
/** One checked user.* operation. Buffer ownership stays in the syscall.
 * Name excludes the prefix. Values are arbitrary bytes, including NULs. */
struct UserAttribute {
    static constexpr char prefix[] = "user.";
    static constexpr unsigned prefix_bytes = sizeof(prefix) - 1;

    unsigned flags;
    const uint8_t* name; ///< Validated suffix or nullptr for LIST.
    unsigned length;
    uint8_t* buffer; ///< Null on a zero-size query, removal or empty value.
    size_t size;

    unsigned operation() const {
        return flags & TU_XATTR_OP_MASK;
    }

    bool changes() const {
        return operation() == TU_XATTR_SET || operation() == TU_XATTR_REMOVE;
    }

    bool matches(const uint8_t* suffix, unsigned bytes) const {
        if (length != bytes || !name)
            return false;
        for (unsigned i = 0; i < bytes; ++i)
            if (name[i] != suffix[i])
                return false;
        return true;
    }
};
}
