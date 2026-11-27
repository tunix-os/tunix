#include "../handoff/internal.hpp"

namespace kernel::device {
using namespace handoff;

bool inspect_xhci(ControllerReader io, XhciState& output) {
    XhciState s;
    uint32_t parameters;
    if (!read(io, 0, s.version_length) || !read(io, 0x10, parameters))
        return false;
    s.operation = s.version_length & 255;
    if (s.operation < 0x20 || (s.operation & 3) || (s.version_length >> 16) < 0x100 ||
        (s.version_length >> 16) > 0x120 || !read(io, s.operation, s.command) ||
        !read(io, s.operation + 4, s.status))
        return false;
    uint32_t next = (parameters >> 16) * 4;
    for (unsigned n = 0; next; ++n) {
        uint32_t header;
        if (n == 256 || next < 0x20 || !read(io, next, header))
            return false;
        if ((header & 255) == 1) {
            if (s.legacy || !read(io, next + 4, s.legacy_control))
                return false;
            s.legacy = next;
            s.legacy_support = header;
        }
        const auto delta = ((header >> 8) & 255) * 4;
        if (delta && next > UINT32_MAX - delta)
            return false;
        next = delta ? next + delta : 0;
    }
    output = s;
    return true;
}

bool claim_halted_xhci(ControllerControl io, ControllerStop& result) {
    if (result.state != StopState::empty)
        return false;
    Transition t{io, result};
    XhciState s;
    // F34 leaves HSEE set. Any running/resetting/saving controller, BIOS
    // semaphore or SMI enable needs the broader firmware quiescence protocol.
    constexpr uint32_t irqs = (1u << 2) | (1u << 3);
    constexpr uint32_t smi = 1u | (1u << 4) | (7u << 13);
    constexpr uint32_t bad_status = (1u << 2) | (1u << 11) | (1u << 12);
    if (!valid(io) || !inspect_xhci(io.registers, s) || !s.legacy ||
        (s.command & ~irqs) || !(s.status & 1) || (s.status & bad_status) ||
        (s.legacy_support & ((1u << 16) | (1u << 24))) || (s.legacy_control & smi))
        return t.fail(StopError::invalid);
    uint32_t ownership, status, command, control;
    if (!t.write(s.legacy, s.legacy_support | (1u << 24)) ||
        !t.sample(s.legacy, ownership) || ownership != (s.legacy_support | (1u << 24)))
        return t.fail(StopError::changed);
    if (!t.write(s.operation, 0) || !t.sample(s.operation, command) ||
        !t.sample(s.operation + 4, status) || !t.sample(s.legacy + 4, control) ||
        command || !(status & 1) || (status & bad_status) || (control & smi))
        return t.fail(StopError::changed);
    return t.done();
}

bool stop_xhci(ControllerControl io, ControllerStop& result) {
    if (result.state != StopState::empty)
        return false;
    Transition t{io, result};
    XhciState s;
    if (!valid(io) || !inspect_xhci(io.registers, s))
        return t.fail(StopError::invalid);
    constexpr uint32_t fatal = (1u << 2) | (1u << 12);
    if ((s.status & fatal) || (s.command & ((1u << 1) | (1u << 8) | (1u << 9))))
        return t.fail(StopError::fatal);
    if (s.legacy) {
        // Request OS ownership; never clear BIOS-owned to fake an acknowledgement.
        if (!t.write(s.legacy, s.legacy_support | (1u << 24)) ||
            !t.poll(s.legacy, (1u << 16) | (1u << 24), 1u << 24, 0, 1000000000ull))
            return false;
        // Disable SMI enables; write zero to W1C events rather than echoing them.
        constexpr uint32_t enables = (1u << 0) | (1u << 4) | (7u << 13);
        const uint32_t control = s.legacy_control & 0xffffu & ~enables;
        uint32_t observed;
        if (!t.write(s.legacy + 4, control) || !t.sample(s.legacy + 4, observed))
            return false;
        if (observed & enables)
            return t.fail(StopError::changed);
    }
    if (!t.poll(s.operation + 4, 1u << 11, 0, fatal, 5000000000ull))
        return false;
    uint32_t command;
    if (!t.sample(s.operation, command))
        return false;
    if (command & ((1u << 1) | (1u << 8) | (1u << 9)))
        return t.fail(StopError::changed);
    constexpr uint32_t run_interrupts = 1 | (1u << 2) | (1u << 3);
    if (!t.write(s.operation, command & ~run_interrupts) ||
        !t.poll(s.operation + 4, 1, 1, fatal, 16000000ull) || !t.sample(s.operation, command))
        return false;
    if (command & run_interrupts)
        return t.fail(StopError::changed);
    return t.done();
}
}
