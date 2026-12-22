// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/credentials.hpp>
#include <kernel/vfs_image.hpp>

namespace kernel::security {
struct ExecIdentity {
    Credentials credentials;
    bool secure = false;
};

// Snapshot metadata is admitted under the inode's image lease. A mount policy
// or inherited no-new-privileges bit suppresses both stored set-ID transitions.
inline long exec_identity(const Credentials& before, const vfs::ImageMetadata& image,
                          bool no_new_privileges, ExecIdentity& output) {
    auto next = before;
    if (!image.nosuid && !no_new_privileges) {
        if (image.mode & 04000) {
            if (image.uid == UINT32_MAX)
                return -TU_EOVERFLOW;
            next.user.effective = image.uid;
        }
        if ((image.mode & 02010) == 02010) {
            if (image.gid == UINT32_MAX)
                return -TU_EOVERFLOW;
            next.group.effective = image.gid;
        }
    }
    next.user.saved = next.user.effective;
    next.group.saved = next.group.effective;
    const bool secure = next.user.real != next.user.effective ||
                        next.group.real != next.group.effective ||
                        next.user.effective != before.user.effective ||
                        next.group.effective != before.group.effective;
    output = {next, secure};
    return 0;
}
}
