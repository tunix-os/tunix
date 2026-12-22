// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "storage.hpp"
#include <tunix/storage_service.h>
#include <tunix/hardware_info.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>

namespace storage_boot {
int enroll(int scope) {
    struct tunix_hardware_query query{};
    query.version = TU_HARDWARE_VERSION;
    query.bytes = sizeof(query);
    query.kind = TU_HARDWARE_BLOCK;
    do {
        if (tunix_hardware_query(&query))
            return errno;
        for (unsigned i = 0; i < query.count; ++i) {
            const auto& device = query.records.blocks[i];
            tunix_storage_request grant{};
            grant.version = TUNIX_STORAGE_VERSION;
            grant.size = sizeof(grant);
            grant.operation = TU_STORAGE_OPEN;
            grant.handle = -1;
            grant.rights = TU_STORAGE_RIGHTS;
            grant.device = device.identity;
            grant.sectors = device.sectors;
            grant.slots[0] = grant.slots[1] = UINT64_MAX;
            const int fd = tunix_storage_control(&grant);
            if (fd < 0) {
                printf("init: storage disk%llu not enrolled error=%d\n", device.identity - 1,
                       errno);
                continue;
            }
            tunix_storage_service_request request{};
            request.operation = TU_STORAGE_BROKER_BOOTSTRAP;
            request.device = device.identity;
            tunix_storage_service_reply reply{};
            int received = -1;
            const int error = tunix_storage_service_call(scope, &request, &reply, fd, &received)
                                  ? errno
                                  : reply.error;
            close(fd);
            if (received >= 0)
                close(received);
            if (error)
                return error;
        }
    } while (query.count);
    tunix_storage_service_request request{};
    request.operation = TU_STORAGE_BROKER_FINISH;
    tunix_storage_service_reply reply{};
    int received = -1;
    const int error =
        tunix_storage_service_call(scope, &request, &reply, -1, &received) ? errno : reply.error;
    if (received >= 0)
        close(received);
    return error ? error : reply.ready ? 0 : EPROTO;
}
}
