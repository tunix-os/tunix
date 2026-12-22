// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <errno.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <tunix/display_metadata.h>
#include <tunix/display_selection.h>

namespace tunix::display {
/** Resolve a client preference against one complete v1 inventory snapshot. */
inline bool choose_connector(const tunix_display_connector* records, unsigned count,
                             unsigned& connector, bool may_nominate = false) {
    const auto usable = [](const tunix_display_connector& output) {
        return (output.enabled & 1) && output.width && output.height &&
               output.width <= UINT32_MAX / 4;
    };
    if (connector != TU_DISPLAY_CONNECTED_OUTPUT)
        return connector < count && usable(records[connector]);
    for (unsigned i = 0; i < count; ++i) {
        if (records[i].enabled & TU_DISPLAY_SEAT_OUTPUT) {
            if (usable(records[i])) {
                connector = i;
                return true;
            }
            // Only a seat owner may select a replacement for a lost output.
            // Ordinary clients wait for the new nomination.
            if (!may_nominate)
                return false;
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (usable(records[i])) {
            connector = i;
            return true;
        }
    }
    return false;
}

/** Consume one inventory packet on a readable, exclusively owned setup socket. */
inline int receive_connector(int fd, unsigned& connector, tunix_display_connector& chosen,
                             uint64_t& provider, bool may_nominate = false) {
    tunix_display_inventory header{};
    const auto bytes = recv(fd, &header, sizeof(header), MSG_PEEK | MSG_TRUNC);
    if (bytes < 0)
        return errno;
    if (header.version != 1 || !header.provider ||
        (connector != TU_DISPLAY_CONNECTED_OUTPUT && connector >= header.count) ||
        size_t(bytes) != sizeof(header) + size_t(header.count) * sizeof(chosen))
        return EPROTO;
    auto* packet = static_cast<tunix_display_inventory*>(malloc(bytes));
    if (!packet)
        return ENOMEM;
    const auto consumed = recv(fd, packet, bytes, MSG_TRUNC);
    int error = 0;
    if (consumed != bytes)
        error = consumed < 0 ? errno : EPROTO;
    else {
        const auto* records = reinterpret_cast<const tunix_display_connector*>(packet + 1);
        if (choose_connector(records, header.count, connector, may_nominate)) {
            chosen = records[connector];
            provider = header.provider;
        } else {
            error = ENODEV;
        }
    }
    free(packet);
    return error;
}

}
