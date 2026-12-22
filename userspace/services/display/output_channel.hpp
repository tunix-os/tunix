// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "lane_event.hpp"
#include "../control_packet.hpp"
#include <tunix/display_inventory.h>
#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <fcntl.h>
#include <sys/mman.h>

namespace tunix::display {
// Event pages carry advisory sequence and arm tickets. Pixel/command writes
// require the separately process-bound grant. A socket detects peer loss.
class EventPage {
public:
    int fd = -1;
    void* mapping = MAP_FAILED;

    bool create(bool producer) {
        fd = tunix_shm_create(4096, O_CLOEXEC);
        if (fd < 0)
            return false;
        mapping = mmap(nullptr, 4096, PROT_READ | (producer ? PROT_WRITE : 0), MAP_SHARED, fd, 0);
        return mapping != MAP_FAILED &&
               !tunix_fd_rights_limit(fd, TU_RIGHT_STAT | TU_RIGHT_TRANSFER | TU_RIGHT_MAP_READ |
                                              (producer ? 0u : unsigned(TU_RIGHT_MAP_WRITE)));
    }

    ~EventPage() {
        if (mapping != MAP_FAILED)
            munmap(mapping, 4096);
        if (fd >= 0)
            close(fd);
    }
};

inline void refuse_open(int fd, int error) {
    const tunix_display_offer response{1, uint32_t(error), 0, 0, 0};
    ::service::control::send(fd, &response, sizeof(response));
}

}
