// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"

namespace kernel::nvme::detail {
bool stop(Controller& c) {
    if (failed(c) || !c.live)
        return false;
    // Serialize admission closure against each namespace's submission path.
    for (unsigned n = 0; n < c.namespace_count; ++n) {
        for (unsigned i = 0; i < c.queue_count; ++i) {
            Lock lock(c.namespaces[n].lanes[i].mutex);
            __atomic_store_n(&c.stopping, true, __ATOMIC_RELEASE);
        }
    }
    const auto end = clock::now() + command_timeout;
    for (;;) {
        bool pending = false;
        for (unsigned n = 0; n < c.namespace_count; ++n) {
            auto& ns = c.namespaces[n];
            for (unsigned i = 0; i < c.queue_count; ++i) {
                auto& lane = ns.lanes[i];
                Lock lock(lane.mutex);
                for (unsigned s = 0; s < lane.pending.size; ++s) {
                    block::Lifecycle::State state;
                    block::Error error;
                    if (!lane.ledger->inspect({s, lane.pending[s].generation}, state, error))
                        continue;
                    if (state == block::Lifecycle::State::quarantined)
                        return false;
                    pending |= state == block::Lifecycle::State::queued ||
                               state == block::Lifecycle::State::active;
                }
            }
        }
        if (failed(c) || clock::now() >= end)
            return false;
        if (!pending)
            break;
        thread::sleep_until(clock::now() + 100000);
    }
    // stop_nvme uses normal SHN and checks SHST before disabling EN. This is
    // supplementary to filesystem flush, not a replacement for its ordering.
    device::ControllerStop transition;
    device::ControllerControl io{{&c, uint32_t(c.bar_bytes),
                                  [](void* p, uint32_t at, uint32_t& value) {
                                      value = read(*static_cast<Controller*>(p), at);
                                      return true;
                                  }},
                                 [](void* p, uint32_t at, uint32_t value) {
                                     write(*static_cast<Controller*>(p), at, value);
                                     return true;
                                 },
                                 [](void*) { return clock::now(); },
                                 [](void*) { thread::sleep_until(clock::now() + 100000); }};
    if (!device::stop_nvme(io, transition))
        return false;
    const auto& f = pci::platform_inventory().functions[c.index];
    auto* config = static_cast<volatile uint8_t*>(c.config.base);
    auto* msix = reinterpret_cast<volatile uint16_t*>(config + f.capabilities[pci::msix] + 2);
    *msix = *msix | 0x4000;
    auto* command = reinterpret_cast<volatile uint16_t*>(config + 4);
    *command = *command & ~4u;
    if ((*command & 4) || !(*msix & 0x4000))
        return false;
    KLOG(info, "nvme", "controller=%u normal shutdown complete; backing retained",
         uint64_t(c.ordinal));
    return true;
}
}
