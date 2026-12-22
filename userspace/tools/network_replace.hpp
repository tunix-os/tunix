// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../services/network/configuration/buffer.hpp"
#include <tunix/network_management.h>
#include <tunix/ipc.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>

namespace network_admin {
/** Freeze the exact prepared bytes before the broker maps them. */
template <class Record>
inline bool replace(int fd, tunix_net_vector request,
                    const network::configuration::Buffer<Record>& records) {
    request.count = records.count;
    request.records_fd = -1;
    if (!records.count)
        return !tunix_network_replace_vector(fd, &request);
    constexpr size_t page_mask = 4095;
    if (records.count > (SIZE_MAX - page_mask) / sizeof(Record)) {
        errno = EOVERFLOW;
        return false;
    }
    const size_t used = records.count * sizeof(Record);
    const size_t bytes = (used + page_mask) & ~page_mask;
    const int object = tunix_shm_create(bytes, O_CLOEXEC);
    if (object < 0)
        return false;
    request.records_fd = object;
    auto* mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0);
    bool result = false;
    if (mapped != MAP_FAILED) {
        memcpy(mapped, records.entries, used);
        result = !munmap(mapped, bytes) && !tunix_shm_add_seals(object, TU_SHM_SEAL_WRITE) &&
                 !tunix_network_replace_vector(fd, &request);
    }
    const int error = errno;
    close(object);
    errno = error;
    return result;
}
}
