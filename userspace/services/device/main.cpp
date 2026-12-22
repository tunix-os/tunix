// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../build_version.hpp"
#include "../../device/control.hpp"
#include "rules.hpp"
#include <tunix/service.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace {
using device_policy::Rules;
using tunix::devices::request;

struct Manager {
    int root, watch;
    Rules rules;
    tunix_device_list list{};
    tunix_device_rule* settings = nullptr;
    size_t capacity = 0;
    bool initialized = false, valid = false;

    ~Manager() {
        tunix_device_list_free(&list);
        free(settings);
    }

    bool prepare(const Rules& policy, bool trusted) {
        if (list.count > capacity) {
            auto* next = static_cast<tunix_device_rule*>(
                reallocarray(settings, list.count, sizeof(tunix_device_rule)));
            if (!next)
                return false;
            settings = next;
            capacity = list.count;
        }
        for (size_t i = 0; i < list.count; ++i) {
            const auto& record = list.records[i];
            auto& row = settings[i];
            if (trusted)
                row = policy.evaluate(list, record);
            else if (tunix_device_settings(record.id, &row)) {
                // Invalid configuration on a cold start or after a crash. Keep
                // existing decisions, deny automatic selection for new hardware.
                row = {};
                row.id = record.id;
                if (record.candidate[0])
                    memcpy(row.driver, "off", 4);
            }
        }
        return true;
    }

    int reconcile() {
        if (tunix_device_snapshot(watch, &list))
            return -1;
        Rules replacement;
        const bool changing = !initialized || list.reload;
        const bool loaded = changing && replacement.load(root);
        if (changing && !loaded) {
            perror("device-srv: rejected rule generation");
            if (list.reload) {
                tunix_device_control failure{};
                failure.operation = TU_DEVM_FAILED;
                failure.reload = list.reload;
                if (request(failure))
                    return -1;
                list.reload = 0;
            }
        }
        if (!prepare(loaded ? replacement : rules, valid || loaded))
            return -1;
        tunix_device_control apply{};
        apply.operation = TU_DEVM_APPLY;
        apply.sequence = list.sequence;
        apply.reload = list.reload;
        apply.data = uintptr_t(settings);
        apply.count = list.count;
        if (request(apply))
            return -1;
        if (loaded) {
            rules.swap(replacement);
            valid = true;
        }
        if (!initialized) {
            // Driver policy is ready. Do not put media I/O on the critical
            // path to the console or the connection directory of another role.
            const char state = valid ? 1 : TU_DEVM_READY_RESTRICTED;
            if (write(5, &state, 1) != 1)
                return -1;
            close(5);
            initialized = true;
        }
        return 0;
    }

    // A retiring medium may be waiting for an unrelated open descriptor.
    // Continue through the other disks and retry only when work remains.
    bool scan_pending() {
        bool retry = false;
        for (size_t i = 0; i < list.count; ++i) {
            const auto& disk = list.records[i];
            if (disk.kind != TU_DEV_DISK ||
                disk.flags & (TU_DEV_F_SCANNED | TU_DEV_F_REMOVING | TU_DEV_F_BUSY))
                continue;
            tunix_device_control probe{};
            probe.operation = TU_DEVM_SCAN;
            probe.sequence = disk.id;
            if (request(probe) && errno != ENODEV && errno != ESTALE) {
                if (errno == EAGAIN || errno == EINTR || errno == ENOMEM)
                    retry = true;
                else
                    dprintf(2, "device-srv: disk%u probe errno=%d\n", disk.unit, errno);
            }
        }
        return retry;
    }
};
}

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "device-srv"))
        return 0;
    if (argc != 3 || strcmp(argv[1], "--service-provider") ||
        tunix_service_role() != TU_ROLE_DEVICE)
        return 77;
    // The supervisor retains the private directory for restart. All public
    // queries use the kernel snapshot ABI, so we need no listener or publisher.
    close(3);
    Manager manager{.root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC),
                    .watch = tunix_device_watch(0, O_NONBLOCK),
                    .rules = {}};
    if (manager.root < 0 || manager.watch < 0) {
        perror("device-srv: subscribe");
        return 1;
    }
    // One wake can cover an entire hub subtree. Snapshotting *on* the watch
    // coalesces a burst and repairs overflow without replaying old decisions.
    pollfd events[]{{4, POLLIN, 0}, {manager.watch, POLLIN, 0}};
    constexpr int retry_ms = 100;
    bool refresh = true;
    for (;;) {
        int wait = -1;
        unsigned interests = 2;
        bool retry_media = false;
        if (refresh && manager.reconcile()) {
            if (errno == EAGAIN || errno == EINTR)
                wait = 0;
            else if (errno == ENOMEM) {
                // An unconsumed notification must not spin a failed allocation.
                wait = retry_ms;
                interests = 1;
            } else {
                perror("device-srv: reconcile");
                return 1;
            }
        } else if (manager.scan_pending()) {
            // Rescan by immutable identity without rebuilding policy on every
            // timeout. A new event still invalidates this snapshot immediately.
            wait = retry_ms;
            retry_media = true;
        }
        int result;
        do {
            result = poll(events, interests, wait);
        } while (result < 0 && errno == EINTR);
        if (result < 0)
            return 1;
        if (events[0].revents)
            return 0;
        refresh = result > 0 || !retry_media;
    }
}
