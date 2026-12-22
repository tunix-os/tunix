// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <tunix/mount.h>

// Only journal options are shared with the kernel. Decoding the full
// six-field table and ordering checks are userspace policy.
namespace tunix::fstab {
inline bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

inline bool number(const char* p, unsigned& out) {
    out = 0;
    if (!*p)
        return false;
    while (*p) {
        if (*p < '0' || *p > '9' || out > (UINT32_MAX - unsigned(*p - '0')) / 10)
            return false;
        out = out * 10 + unsigned(*p++ - '0');
    }
    return true;
}

/// Decode one ext4 journaling token. Also used for s_mount_opts, which
/// cannot supply any of the access or namespace flags accepted by fstab.
inline bool journal_option(const char* token, unsigned& set, unsigned& clear) {
    if (equal(token, "data=ordered") || equal(token, "data=writeback") ||
        equal(token, "data=journal")) {
        set = equal(token, "data=ordered")   ? TU_MOUNT_DATA_ORDERED
              : equal(token, "data=journal") ? TU_MOUNT_DATA_JOURNAL
                                             : TU_MOUNT_DATA_WRITEBACK;
        clear = TU_MOUNT_DATA_MASK & ~set;
    } else if (equal(token, "fast_commit") || equal(token, "nofast_commit")) {
        set = equal(token, "fast_commit") ? TU_MOUNT_FAST_COMMIT : TU_MOUNT_NOFAST_COMMIT;
        clear = TU_MOUNT_FAST_MASK & ~set;
    } else {
        for (const auto* p = "commit="; *p; ++p)
            if (*token++ != *p)
                return false;
        unsigned seconds;
        if (!number(token, seconds) || seconds > (UINT32_MAX >> TU_MOUNT_COMMIT_SHIFT))
            return false;
        set = (seconds ? seconds : unsigned(TU_MOUNT_COMMIT_DEFAULT)) << TU_MOUNT_COMMIT_SHIFT;
        clear = TU_MOUNT_COMMIT_MASK & ~set;
    }
    return true;
}
}
