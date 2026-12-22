// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "control.hpp"
#include <stdlib.h>

using tunix::devices::request;

int tunix_device_watch(uint32_t kinds, unsigned flags) {
    tunix_device_control r{};
    r.operation = TU_DEVM_WATCH;
    r.kinds = kinds;
    r.flags = flags;
    return request(r);
}

int tunix_device_snapshot(int fd, tunix_device_list* list) {
    if (!list || (list->capacity && !list->records)) {
        errno = EINVAL;
        return -1;
    }
    for (;;) {
        tunix_device_control r{};
        r.operation = TU_DEVM_SNAPSHOT;
        r.fd = fd;
        r.data = uintptr_t(list->records);
        r.count = list->capacity;
        if (!request(r)) {
            list->count = r.count;
            list->sequence = r.sequence;
            list->reload = r.reload;
            return 0;
        }
        if (errno == EAGAIN) {
            sched_yield();
            continue;
        }
        if (errno != ENOSPC || r.count <= list->capacity)
            return -1;
        // Reserve headroom for an arriving subtree. Fall back to the
        // observed count if the extra space would prevent an exact fit.
        auto capacity = r.count;
        if (list->capacity <= SIZE_MAX / 2 && list->capacity * 2 > capacity)
            capacity = list->capacity * 2;
        auto* next = static_cast<tunix_device_record*>(
            reallocarray(list->records, capacity, sizeof(tunix_device_record)));
        if (!next && capacity > r.count) {
            capacity = r.count;
            next = static_cast<tunix_device_record*>(
                reallocarray(list->records, capacity, sizeof(tunix_device_record)));
        }
        if (!next)
            return -1;
        list->records = next;
        list->capacity = capacity;
    }
}

void tunix_device_list_free(tunix_device_list* list) {
    if (list) {
        free(list->records);
        *list = {};
    }
}

int tunix_device_lookup(uint64_t id, tunix_device_record* record) {
    tunix_device_control r{};
    r.operation = TU_DEVM_LOOKUP;
    r.sequence = id;
    r.data = uintptr_t(record);
    return request(r);
}

int tunix_device_from_fd(int fd, tunix_device_record* record) {
    tunix_device_control r{};
    r.operation = TU_DEVM_FROM_FD;
    r.fd = fd;
    r.data = uintptr_t(record);
    return request(r);
}

int tunix_device_settings(uint64_t id, tunix_device_rule* rule) {
    tunix_device_control r{};
    r.operation = TU_DEVM_SETTINGS;
    r.sequence = id;
    r.data = uintptr_t(rule);
    return request(r);
}

int tunix_device_reload() {
    tunix_device_control r{};
    r.operation = TU_DEVM_RELOAD;
    return request(r);
}

int tunix_device_settle() {
    tunix_device_control r{};
    r.operation = TU_DEVM_SETTLE;
    return request(r);
}
