// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <tunix/storage.h>

namespace service::storage {
/** Broker startup policy. Kernel grants are an independent ceiling; a config
 * file can remove rights, never create them. Nonroot access also requires the
 * current user-srv administrator/password decision for the exact requester.
 * @see storage-capabilities.md */
struct Policy {
    unsigned workers = 2; ///< Scheduler-managed control workers, subject to thread admission.
    uint32_t root_rights = TU_STORAGE_RIGHTS & ~TU_STORAGE_DELEGATE;
    /// 0 disables new removable mounts, 1 permits read-only, 2 also writable.
    /// Clean detachment of an existing scoped mount remains available.
    unsigned removable = 2;
    uint32_t admin_rights = TU_STORAGE_RIGHTS & ~TU_STORAGE_DELEGATE;
    /** Transactional strict parsing; errors leave this object unchanged. */
    int parse(const char*, size_t);
    /** Missing file retains defaults; otherwise require a root-owned regular file. */
    int load(const char* path = "/etc/storage-srv.conf");

    bool permits(uint32_t uid, unsigned rights) const {
        return !(rights & ~(uid ? admin_rights : root_rights));
    }
};
}
