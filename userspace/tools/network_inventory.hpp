// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../services/network/configuration/buffer.hpp"
#include <tunix/network_management.h>
#include <errno.h>
#include <string.h>

namespace network_admin {
using Records = network::configuration::Buffer<tunix_net_record>;

/** Gather one complete generation before printing or selecting an interface.
 * A refused continuation leaves the caller without a partial inventory. */
inline bool inventory(int fd, tunix_net_message& page, Records& result, unsigned kind = 0) {
    Records pending;
    do {
        if (tunix_network_management(fd, &page))
            return false;
        for (unsigned i = 0; i < page.count; ++i) {
            const auto& record = page.records[i];
            if ((!kind || record.kind == kind) && !pending.append(record)) {
                errno = ENOMEM;
                return false;
            }
        }
    } while (page.cursor);
    result = static_cast<Records&&>(pending);
    return true;
}

inline tunix_net_record* link(Records& records, const char* name) {
    if (strlen(name) < sizeof(tunix_net_record::name))
        for (auto& record : records)
            if (record.kind == TU_NET_LINK && !strncmp(record.name, name, sizeof(record.name)))
                return &record;
    return nullptr;
}

inline const char* name(const Records& records, uint64_t id) {
    for (const auto& record : records)
        if (record.kind == TU_NET_LINK && record.interface_id == id)
            return record.name;
    return "?";
}
}
