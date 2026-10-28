#include <kernel/irq_shared.hpp>
#include <kernel/irq.hpp>
#include <kernel/wait.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>

namespace kernel::irq {
namespace {
struct Line {
    SharedHandlers handlers;
    Route* route = nullptr;
    uint32_t gsi = 0;
    uint64_t unclaimed = 0;
    bool used = false, low = false, failed = false;
};

constinit Line lines[16];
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
    unsigned selected = 16;
    for (unsigned i = 0; i < 16; ++i) {
        if (lines[i].used && lines[i].gsi == gsi) {
            selected = i;
            break;
        }
        if (!lines[i].used && selected == 16)
            selected = i;
    }
    if (selected == 16)
        return false;
    auto& line = lines[selected];
    if (line.failed || (line.used && line.low != low))
        return false;
    if (!line.route) {
        line.used = true;
        line.gsi = gsi;
        line.low = low;
        line.unclaimed = 0;
        line.route = create({gsi}, true, low, dispatch, &line);
        if (!line.route)
            return false;
    }
    x86::IrqGuard irq;
    SharedMember member;
    if (!line.handlers.bind(handler, pointer, member))
        return false;
    token = {member, uint8_t(selected)};
    return true;
}

bool enable_shared(SharedToken token, bool value) {
    Control guard;
    if (!guard.held || token.line >= 16)
        return false;
    auto& line = lines[token.line];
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
    if (!guard.held || token.line >= 16)
        return false;
    auto& line = lines[token.line];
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
