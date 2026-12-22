// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "nic_contract.hpp"
#include <tunix/nic_queue.h>
#include <sys/mman.h>
#include "directional_event.hpp"

namespace network::nic {
/** One local alias set. No destructor implies device retirement: the owner must
 * stop CPU access and prove device access ended before explicitly releasing it.
 * Kernel-created objects have immutable mapping ceilings and no exported FDs.
 */
struct Mappings {
    tunix_nic_queue value{};

    int create(int scope, unsigned direction, unsigned entries = min_entries) {
        value = {TUNIX_NIC_QUEUE_VERSION, sizeof(value), scope, direction, entries, 0, 0, 0, {}};
        const int result = tunix_nic_queue_control(TU_NIC_QUEUE_CREATE, &value);
        if (result)
            value = {}; // A failed copyout may have written only a prefix.
        return result;
    }

    int attach(int connection, uint64_t identity) {
        value = {TUNIX_NIC_QUEUE_VERSION, sizeof(value), connection, 0, 0, 0, identity, 0, {}};
        const int result = tunix_nic_queue_control(TU_NIC_QUEUE_ATTACH, &value);
        if (result)
            value = {};
        return result;
    }

    void release() {
        if (!value.identity)
            return;
        for (unsigned i = 0; i < 6; ++i) {
            const size_t bytes =
                i == 0 || i == 3 ? (size_t(value.entries) * 64 + 4095) & ~size_t(4095) : 4096;
            if (value.mapping[i])
                munmap(reinterpret_cast<void*>(value.mapping[i]), bytes);
        }
        tunix_nic_queue_control(TU_NIC_QUEUE_RELEASE, &value);
        value = {};
    }

    Identity identity() const {
        return {value.driver, value.identity, value.direction};
    }

    Submission* submissions() const {
        return reinterpret_cast<Submission*>(value.mapping[0]);
    }

    Cursor* cursor(unsigned index) const {
        return reinterpret_cast<Cursor*>(value.mapping[index]);
    }

    /// Spare cache lines of the SQ producer/consumer pages; ring cursors stay unchanged.
    tunix::service::DirectionalState* notice(unsigned component) const {
        return reinterpret_cast<tunix::service::DirectionalState*>(value.mapping[component] + 64);
    }

    Completion* completions() const {
        return reinterpret_cast<Completion*>(value.mapping[3]);
    }
};
}
