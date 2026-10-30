#include <kernel/controller_handoff.hpp>

namespace kernel::device {
namespace {
bool read(ControllerReader io, uint32_t offset, uint32_t& value) {
    return io.read && io.bytes >= 4 && !(offset & 3) && offset <= io.bytes - 4 &&
           io.read(io.context, offset, value) && value != UINT32_MAX;
}

struct Transition {
    ControllerControl io;
    ControllerStop& result;

    bool fail(StopError error) {
        result.error = error;
        result.state = result.published ? StopState::retained : StopState::refused;
        return false;
    }

    bool write(uint32_t offset, uint32_t value) {
        result.published = true;
        result.state = StopState::retained;
        return io.write(io.registers.context, offset, value) || fail(StopError::write);
    }

    bool sample(uint32_t offset, uint32_t& value) {
        return read(io.registers, offset, value) || fail(StopError::read);
    }

    bool poll(uint32_t offset, uint32_t mask, uint32_t expected, uint32_t fatal, uint64_t timeout) {
        const auto start = io.now(io.registers.context);
        // The iteration cap also contains a broken clock or a test transport
        // whose pause callback fails to advance time.
        for (unsigned i = 0; i < 100000; ++i) {
            uint32_t status;
            if (!sample(offset, status))
                return false;
            result.last_status = status;
            if (status & fatal)
                return fail(StopError::fatal);
            if ((status & mask) == expected)
                return true;
            const auto now = io.now(io.registers.context);
            if (now < start || now - start >= timeout)
                return fail(StopError::timeout);
            io.pause(io.registers.context);
        }
        return fail(StopError::timeout);
    }

    bool done() {
        result.state = StopState::stopped;
        return true;
    }
};

bool valid(ControllerControl io) {
    return io.registers.read && io.write && io.now && io.pause;
}
}

bool inspect_nvme(ControllerReader io, NvmeState& output) {
    NvmeState s;
    if (!read(io, 0, s.capability_low) || !read(io, 4, s.capability_high) ||
        !read(io, 8, s.version) || !read(io, 0x14, s.command) || !read(io, 0x1c, s.status))
        return false;
    const auto major = s.version >> 16;
    if (!s.capability_low || (major != 1 && major != 2))
        return false;
    output = s;
    return true;
}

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
        if (n == 256 || next < 0x400 || !read(io, next, header))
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

bool stop_nvme(ControllerControl io, ControllerStop& result) {
    if (result.state != StopState::empty)
        return false;
    Transition t{io, result};
    NvmeState s;
    if (!valid(io) || !inspect_nvme(io.registers, s))
        return t.fail(StopError::invalid);
    if ((s.status & 2) || (s.command & (3u << 14)) == (3u << 14))
        return t.fail(StopError::fatal);
    if (!(s.command & 1)) {
        if (s.status & 1)
            return t.fail(StopError::changed);
        return t.done();
    }
    if (!(s.status & 1) || (s.command & (3u << 14)) == (2u << 14))
        return t.fail(StopError::changed); // No adoption of an abrupt shutdown.
    // Normal shutdown completes media processing before clearing EN. PCI MSI-X
    // is masked separately by the owning provider; INTMS alone cannot mask it.
    const auto shutdown = (s.command & ~(3u << 14)) | (1u << 14);
    if (!t.write(0x14, shutdown) || !t.poll(0x1c, (3u << 2) | (1u << 6), 2u << 2, 2, 5000000000ull))
        return false;
    uint32_t command;
    if (!t.sample(0x14, command) || command != shutdown)
        return result.error != StopError::none ? false : t.fail(StopError::changed);
    if (!t.write(0x14, command & ~1u))
        return false;
    // CAP.TO bounds the controller disable transition in 500-ms units. Bound
    // our initial provider to at most five seconds; timeout retains everything.
    uint64_t timeout = (uint64_t((s.capability_low >> 24) & 255) + 1) * 500000000ull;
    if (timeout > 5000000000ull)
        timeout = 5000000000ull;
    if (!t.poll(0x1c, 1, 0, 2, timeout) || !t.sample(0x14, command))
        return false;
    if (command & 1)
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
