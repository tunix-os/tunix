// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/irq_shared.hpp>
#include <kernel/object_index.hpp>
#include <kernel/irq.hpp>
#include <kernel/wait.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>

namespace kernel::irq {
namespace {
struct Line {
    ObjectNode node;
    SharedHandlers handlers;
    Route* route = nullptr;
    uint32_t gsi = 0;
    uint64_t unclaimed = 0;
    bool low = false, failed = false;
};

ObjectIndex lines;
thread::Mutex control;

bool context() {
    return !x86::current_cpu().id.value && !x86::current_cpu().interrupt_depth &&
           preempt::can_block() && thread::affinity(*thread::current()) == 1;
}

void dispatch(void* pointer) {
    auto& line = *static_cast<Line*>(pointer);
    if (line.handlers.dispatch()) {
        line.unclaimed = 0;
    } else if (++line.unclaimed == 1024) {
        line.failed = true;
        if (!mask_from_interrupt(*line.route)) {
            debug::panic("irq", "shared-line storm masking failed");
        }
        KLOG(error, "irq", "unclaimed shared GSI=%u masked; subscribers retained",
             uint64_t(line.gsi));
    }
}

struct Control {
    bool held = context() && control.lock();

    ~Control() {
        if (held)
            control.unlock();
    }
};
}

bool subscribe(uint32_t gsi, bool low, SharedHandler handler, void* pointer, SharedToken& token) {
    Control guard;
    if (!guard.held || !handler)
        return false;
    auto* node = lines.find(gsi);
    auto* selected = node ? static_cast<Line*>(node->object) : nullptr;
    if (!selected) {
        if (!valid_gsi({gsi}))
            return false;
        auto* backing = memory::allocate(sizeof(Line), alignof(Line));
        if (!backing)
            return false;
        selected = new (backing) Line{};
        selected->gsi = gsi;
        selected->low = low;
        if (!lines.insert(selected->node, gsi, selected))
            debug::panic("irq", "duplicate GSI record");
    }
    auto& line = *selected;
    if (line.failed || line.low != low || !line.handlers.prepare())
        return false;
    if (!line.route) {
        line.unclaimed = 0;
        line.route = create({gsi}, true, low, dispatch, &line);
        if (!line.route)
            return false;
    }
    x86::IrqGuard irq;
    SharedMember member;
    if (!line.handlers.bind(handler, pointer, member))
        return false;
    token = {member, gsi};
    return true;
}

bool enable_shared(SharedToken token, bool value) {
    Control guard;
    auto* node = guard.held ? lines.find(token.line) : nullptr;
    if (!node)
        return false;
    auto& line = *static_cast<Line*>(node->object);
    x86::IrqGuard irq;
    if (!line.route || line.failed || !line.handlers.enable(token.member, value))
        return false;
    const bool okay = line.handlers.enabled() ? unmask(*line.route) : mask(*line.route);
    if (!okay) {
        line.failed = true;
        (void)mask(*line.route);
    }
    return okay;
}

bool unsubscribe(SharedToken token) {
    Control guard;
    auto* node = guard.held ? lines.find(token.line) : nullptr;
    if (!node)
        return false;
    auto& line = *static_cast<Line*>(node->object);
    {
        x86::IrqGuard irq;
        if (!line.route || !line.handlers.remove(token.member))
            return false;
        if (line.handlers.members()) {
            const bool okay = line.handlers.enabled() || mask(*line.route);
            if (!okay)
                line.failed = true;
            return okay;
        }
        if (!mask(*line.route)) {
            line.failed = true;
            return false;
        }
    }
    // Callback storage remains pinned even on timeout. No caller context is
    // reachable after the BSP IRQ-excluded removal; pending vectors still EOI.
    const auto deadline = clock::now() + 100000000;
    do {
        if (retire(*line.route)) {
            line.route = nullptr;
            return true;
        }
        thread::yield();
    } while (clock::now() < deadline);
    line.failed = true;
    return false;
}
}
