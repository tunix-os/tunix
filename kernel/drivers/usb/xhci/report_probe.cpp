#include "internal.hpp"
#include <kernel/usb/xhci_context.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>

namespace kernel::usb::xhci::detail {
bool report_probe(Controller& c, Controller::Device& d, const Configuration& config) {
    const AlternateDescription* keyboard = nullptr;
    const EndpointDescription* endpoint = nullptr;
    for (unsigned i = 0; i < config.alternate_count; ++i) {
        const auto& a = config.alternates[i];
        if (a.alternate || a.device_class != 3 || a.subclass != 1 || a.protocol != 1)
            continue;
        for (unsigned e = 0; e < a.endpoint_count; ++e) {
            const auto& candidate = a.endpoints[e];
            if ((candidate.address & 128) && (candidate.attributes & 3) == 3) {
                if (keyboard)
                    return false;
                keyboard = &a;
                endpoint = &candidate;
            }
        }
    }
    if (!keyboard)
        return true;
    size_t actual;
    auto* input = page(c, d.page);
    const auto rate = d.rate;
    if (!d.interrupt.initialize(reinterpret_cast<Trb*>(page(c, d.page + 4)), iova(d.page + 4),
                                256) ||
        !interrupt_context(input, 4096, c.capability.context64, page(c, d.page + 1), rate,
                           *endpoint, iova(d.page + 4)))
        return false;
    Trb done;
    if (!command(c, {iova(d.page), 0, (12u << 10) | (uint32_t(d.slot) << 24)}, done) ||
        !control(c, d, {0, 9, config.value, 0, 0}, actual) ||
        !control(c, d, {0x81, 6, 0x2200, keyboard->number, keyboard->report_bytes}, actual) ||
        actual != keyboard->report_bytes ||
        !control(c, d, {0x21, 11, 0, keyboard->number, 0}, actual) ||
        !control(c, d, {0x21, 10, 0x100, keyboard->number, 0}, actual))
        return false;
    // SET_IDLE requests a periodic boot report even with no key transitions.
    // The host controller schedules IN tokens; the CPU waits for completion.
    const unsigned index = (endpoint->address & 15) * 2 + 1;
    d.interrupt_index = index;
    Trb request{iova(d.page + 5), 8, (1u << 10) | (1u << 5) | (1u << 2)};
    uint64_t terminal;
    if (!d.interrupt.submit(&request, 1, terminal))
        return false;
    asm volatile("sfence" ::: "memory");
    write(c, c.capability.doorbells + d.slot * 4, index);
    KLOG(info, "xhci", "keyboard interrupt probe armed port=%u", uint64_t(d.port));
    // Native gadget implementations may record SET_IDLE without generating
    // periodic reports. Allow the remote operator to supply a key transition.
    const auto deadline = clock::now() + (TUNIX_N100_HANDOFF ? 30000000000ull : 1000000000ull);
    do {
        Trb event;
        for (unsigned budget = 0; budget < 256 && c.events.pop(event); ++budget) {
            acknowledge(c);
            const auto type = (event.control >> 10) & 63;
            if (type == 34)
                continue;
            if (type != 32 || event.parameter != terminal || (event.control >> 24) != d.slot ||
                ((event.control >> 16) & 31) != index || (event.control & 4) ||
                (event.status >> 24) != 1 || (event.status & 0xffffff) ||
                !d.interrupt.complete(terminal)) {
                KLOG(error, "xhci", "interrupt probe rejected type=%u code=%u residual=%u",
                     uint64_t(type), uint64_t(event.status >> 24),
                     uint64_t(event.status & 0xffffff));
                return false;
            }
            KLOG(info, "xhci", "keyboard interrupt report received port=%u interface=%u bytes=8",
                 uint64_t(d.port), uint64_t(keyboard->number));
            // Exercise retirement with a new submitted IN still owned by the
            // controller. Disable periodic idle reports, but a concurrent key
            // event may still complete: the closing path must handle either.
            if (!control(c, d, {0x21, 10, 0, keyboard->number, 0}, actual) ||
                !d.interrupt.submit(&request, 1, terminal))
                return false;
            asm volatile("sfence" ::: "memory");
            write(c, c.capability.doorbells + d.slot * 4, index);
            return true;
        }
        thread::sleep_until(clock::now() + 100000);
    } while (clock::now() < deadline);
    KLOG(error, "xhci", "interrupt report timed out; backing retained");
    return false;
}
}
