#include <kernel/usb/xhci_start.hpp>
#include "../../handoff/internal.hpp"

namespace kernel::usb::xhci {
namespace {
bool address(uint64_t value, unsigned alignment, bool wide) {
    return value && !(value & (alignment - 1)) && (wide || !(value >> 32));
}
}

bool start(device::ControllerControl io, const Capability& expected, const BootMemory& m,
           ControllerStart& out, RunGate gate) {
    using namespace device;
    if (out.transition.state != StopState::empty)
        return false;
    handoff::Transition t{io, out.transition};
    Capability c;
    if (!gate.enable || !handoff::valid(io) || !inspect(io.registers, c) ||
        c.operation != expected.operation || c.runtime != expected.runtime ||
        c.doorbells != expected.doorbells || c.version != expected.version ||
        c.slots != expected.slots || c.ports != expected.ports ||
        c.scratchpads != expected.scratchpads || c.interrupters != expected.interrupters ||
        c.context64 != expected.context64 || c.address64 != expected.address64 ||
        c.extended != expected.extended || !m.slots || m.slots > c.slots || m.event_entries < 16 ||
        m.event_entries > 4096 || !address(m.dcbaa, 64, c.address64) ||
        !address(m.commands, 64, c.address64) || !address(m.events, 64, c.address64) ||
        !address(m.erst, 64, c.address64) || m.event_entries * 16 > 65536 - (m.events & 65535))
        return t.fail(StopError::invalid);
    const auto sample = [&](uint32_t at, uint32_t& value) {
        out.failed_offset = at;
        return t.sample(at, value);
    };
    const auto write = [&](uint32_t at, uint32_t value) {
        out.failed_offset = at;
        return t.write(at, value);
    };
    const auto write64 = [&](uint32_t at, uint64_t value) {
        // xHCI permits aligned dword accesses; low dword precedes high dword.
        return write(at, uint32_t(value)) && write(at + 4, uint32_t(value >> 32));
    };
    const auto poll = [&](uint32_t at, uint32_t mask, uint32_t value) {
        out.failed_offset = at;
        return t.poll(at, mask, value, 0, 1000000000ull);
    };
    uint32_t status, command;
    // Firmware handoff and controller halt belong to the platform adapter.
    // Never initiate a reset against a still-running controller.
    if (!sample(c.operation + 4, status) || !sample(c.operation, command))
        return false;
    if (!(status & 1) || (command & 1) || (command & 2))
        return t.fail(StopError::changed);
    if (!poll(c.operation + 4, 1u << 11, 0) || !write(c.operation, 2) || !poll(c.operation, 2, 0) ||
        !poll(c.operation + 4, 1u << 11, 0))
        return false;
    if (!sample(c.operation + 4, status) || !(status & 1))
        return t.fail(StopError::changed);
    // Reset has retired firmware ring pointers. The controller may fetch ERST
    // as soon as its address is published, even before Run: enable the protected
    // DMA source now, with the remapped route already installed.
    if (!gate.enable(gate.context))
        return t.fail(StopError::changed);
    // Only interrupter zero is used. All backing was registered before entry.
    const auto intr = c.runtime + 0x20;
    if (!write(c.operation + 0x38, m.slots) || !write64(c.operation + 0x30, m.dcbaa) ||
        !write64(c.operation + 0x18, m.commands | 1) || !write(intr, 0) || !write(intr + 4, 0) ||
        !write(intr + 8, 1) || !write64(intr + 0x10, m.erst) || !write64(intr + 0x18, m.events) ||
        !write(intr, 2))
        return false;
    if (!write(c.operation, 5) || !poll(c.operation + 4, 1, 0))
        return false;
    if (!sample(c.operation + 4, status) || (status & ((1u << 2) | (1u << 12))))
        return t.fail(StopError::fatal);
    if (!sample(c.operation, command) || (command & 5) != 5)
        return t.fail(StopError::changed);
    out.failed_offset = 0;
    return t.done();
}
}
