// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Intel HD Audio 1.0a sections 3 and 6. Reset and descriptor ordering
// follow Linux 7.2 sound/hda/core/{controller,stream}.c. Tunix grants a
// read-only status page and PCM, keeping descriptor tables kernel-private.
#include <kernel/audio_policy.hpp>
#include <kernel/clock.hpp>
#include <kernel/device_provider.hpp>
#include <kernel/thread.hpp>
#include <kernel/virtual_memory.hpp>
#include <tunix/audio_device.h>
#include <tunix/abi.h>
#include <new>

namespace kernel::device {
namespace {
using namespace tunix::hda;
using Registers = volatile uint32_t*;
constexpr unsigned control_reg = 0x08 / 4;
constexpr unsigned int_control = 0x20 / 4, int_status = 0x24 / 4;
constexpr unsigned ic_write = 0x60 / 4, ic_reply = 0x64 / 4, ic_status = 0x68;
constexpr uint8_t reset = 1, run = 2, events = 0x1c;
constexpr uint32_t stream_irq_mask = (1u << max_streams) - 1;

struct Geometry {
    uint16_t caps, codecs;
};

volatile uint8_t& byte(Registers r, unsigned offset) {
    return reinterpret_cast<volatile uint8_t*>(r)[offset];
}

volatile uint16_t& half(Registers r, unsigned offset) {
    return reinterpret_cast<volatile uint16_t*>(r)[offset / 2];
}

bool valid(Registers r) {
    const auto caps = half(r, 0);
    return byte(r, 3) == 1 && caps != 0xffff && streams(caps) != 0;
}

void mask(Registers r) {
    r[int_control] = 0;
}

void arm(Registers r) {
    r[int_control] = (1u << 31) | ((1u << streams(half(r, 0))) - 1);
}

// A bit reports at least one completion. Only LPIB measures actual progress
// when multiple descriptors completed in one interrupt. Leave errors latched
// until stop so the driver can report them even after a coalesced wake.
bool pending(Registers r) {
    auto status = r[int_status] & stream_irq_mask;
    if (!status)
        return false;
    while (status) {
        auto index = unsigned(__builtin_ctz(status));
        status &= status - 1;
        byte(r, base(index) + 3) = 4;
    }
    return true;
}

void clear(Registers r) {
    for (unsigned i = 0; i < streams(half(r, 0)); ++i)
        byte(r, base(i) + 3) = events;
}

bool quiescent(Registers r) {
    if (!valid(r) || r[int_control] || (byte(r, 0x4c) & 2) || (byte(r, 0x5c) & 2))
        return false;
    for (unsigned i = 0; i < streams(half(r, 0)); ++i)
        if (byte(r, base(i)) & run)
            return false;
    return true;
}

template <class Test> bool wait_for(Test done) {
    // Only control paths call this helper. Immediate verbs normally complete
    // in the first read. Do not permit a failed controller to hang admission.
    const auto deadline = clock::now() + 100000000;
    do {
        if (done())
            return true;
        clock::delay(10000);
    } while (clock::now() < deadline);
    return false;
}

bool drain(Registers r) {
    if (!valid(r))
        return false;
    mask(r);
    for (unsigned i = 0; i < streams(half(r, 0)); ++i)
        byte(r, base(i)) = 0;
    byte(r, 0x4c) = 0; // CORBCTL
    byte(r, 0x5c) = 0; // RIRBCTL
    if (!wait_for([&] { return quiescent(r); }))
        return false;
    r[0x70 / 4] = 0; // No position-buffer DMA across grants.
    r[control_reg] = 0;
    return wait_for([&] { return !(r[control_reg] & 1); }) && quiescent(r);
}

bool discover(Registers r, QueueGeometry& queues) {
    if (!valid(r) || !queues.transport || !drain(r))
        return false;
    const auto caps = half(r, 0);
    new (queues.transport) Geometry{caps, 0};
    queues.queue_bytes = streams(caps) * area;
    return true;
}

bool sanitize(Registers r, uint64_t physical, const QueueGeometry& queues) {
    if (!drain(r))
        return false;
    if (!physical)
        return true;
    auto& g = *static_cast<Geometry*>(queues.transport);
    // Hold reset at least 100 us. After release codecs need 25 frames to
    // announce their addresses. Do not probe an unreported codec address.
    clock::delay(500000);
    r[control_reg] = 1;
    if (!wait_for([&] { return r[control_reg] & 1; }))
        return false;
    clock::delay(1000000);
    g.codecs = half(r, 0x0e) & 0x7fff;
    return valid(r) && g.caps == half(r, 0) && quiescent(r);
}

bool start_io(Registers r, uint64_t, const QueueGeometry&) {
    return valid(r) && (r[control_reg] & 1);
}

bool readback(Registers r) {
    asm volatile("mfence" ::: "memory");
    // This observation orders the prior interrupt mask. The generic
    // revocation path stops DMA and verifies link reset in drain() next.
    return valid(r) && r[int_control] == 0;
}

bool allowed(uint32_t verb) {
    // Addressed parameter reads and audio path controls only. In particular
    // no vendor coefficients, GPIO, subsystem ID or firmware commands.
    switch ((verb >> 8) & 0xfff) {
    case 0xf00: // parameter
    case 0xf01:
    case 0xf02: // connection select/list
    case 0xf05:
    case 0xf06:
    case 0xf07:
    case 0xf09:
    case 0xf0d:
    case 0xf1c:
    case 0x701:
    case 0x706: // connection select, converter stream
        return true;
    case 0xf2e:
        return (verb & 255) == 8; // ELD size
    case 0xf2f:
        return true; // ELD byte
    case 0x72d:
        return (verb & 255) == 1; // stereo converter
    case 0x730:
        return !(verb & 255); // audio packet, first byte
    case 0x731:
        return true; // packet data
    case 0x732:
        return !(verb & 255) || (verb & 255) == 0xc0;
    case 0x734:
        return !(verb & 8); // channel/slot
    case 0x705:
        return !(verb & 255); // D0
    case 0x707:
        return !(verb & 0x18); // pin direction and reference
    case 0x70c:
        return (verb & 255) == 2; // external amplifier enable
    case 0x70d:
        return !(verb & 0xfe); // digital enable
    default:
        const auto wide = (verb >> 16) & 15;
        return wide == 3 || wide == 0xa || wide == 0xb || (wide == 2 && rate(uint16_t(verb)));
    }
}

long codec(Registers r, const Geometry& g, uint32_t value, tunix_device_request& reply) {
    if (!(g.codecs & (1u << (value >> 28))) || !allowed(value))
        return -TU_EINVAL;
    if (half(r, ic_status) & 1)
        return -TU_EIO;
    half(r, ic_status) = 2;
    r[ic_write] = value;
    half(r, ic_status) = 1;
    if (!wait_for([&] { return (half(r, ic_status) & 3) == 2; }))
        return -TU_EIO;
    reply.sequence = r[ic_reply];
    half(r, ic_status) = 2;
    return 0;
}

struct Buffer {
    uint64_t address;
    uint32_t bytes, ioc;
};

static_assert(sizeof(Buffer) * periods == descriptors);

bool stop_engine(Registers r, unsigned sd) {
    byte(r, sd) = 0;
    if (!wait_for([&] { return !(byte(r, sd) & run); }))
        return false;
    byte(r, sd + 3) = events;
    byte(r, sd) = reset;
    if (!wait_for([&] { return byte(r, sd) & reset; }))
        return false;
    byte(r, sd) = 0;
    return wait_for([&] { return !(byte(r, sd) & (run | reset)); });
}

long command_io(Registers r, const QueueGeometry& queues, uint64_t physical,
                tunix_device_request& request) {
    const auto& g = *static_cast<const Geometry*>(queues.transport);
    const auto op = Control(request.argument >> 32);
    const auto arg = uint32_t(request.argument);
    if (op == Control::verb)
        return codec(r, g, arg, request);
    const uint16_t wire = arg;
    const auto index = arg >> 16;
    if (index >= streams(g.caps))
        return -TU_EINVAL;
    const auto sd = base(index);
    if (op == Control::stop && !wire)
        return stop_engine(r, sd) ? 0 : -TU_EIO;
    if (op != Control::begin || !rate(wire) || !physical)
        return -TU_EINVAL;
    if (byte(r, sd) & run)
        return -TU_EBUSY;
    if (!stop_engine(r, sd))
        return -TU_EIO;

    // All regions are IOVAs inside this device's exact grant. Keep the BDL
    // page outside CPU mappings, after the stream areas exposed to hda-drv.
    constexpr uint64_t start = audio::hda_iova;
    const auto bytes = period_bytes(wire);
    auto* bdl = static_cast<Buffer*>(memory::physical_pointer({physical})) + index * periods;
    const auto table = start + queues.queue_bytes + index * descriptors;
    for (unsigned i = 0; i < periods; ++i)
        bdl[i] = {start + index * area + i * bytes, bytes, 1};
    asm volatile("mfence" ::: "memory");
    byte(r, sd + 2) = tag(g.caps, index) << 4;
    r[(sd + 8) / 4] = periods * bytes;
    half(r, sd + 12) = periods - 1;
    half(r, sd + 18) = wire;
    r[(sd + 24) / 4] = uint32_t(table);
    r[(sd + 28) / 4] = uint32_t(table >> 32);
    if (half(r, sd + 18) != wire || r[(sd + 8) / 4] != periods * bytes)
        return -TU_EIO;
    byte(r, sd) = run | events;
    return wait_for([&] { return byte(r, sd) & run; }) ? 0 : -TU_EIO;
}

bool emulator_bars(void*, const pci::Function& f, pci::Bar* bars, size_t& count) {
    // The QEMU ICH models expose a single 16 KiB BAR, independently verified
    // by PCI sizing. This is not a resource assignment for physical systems.
    if (!f.bars[0] || (f.bars[0] & 15))
        return false;
    for (unsigned i = 1; i < 6; ++i)
        if (f.bars[i])
            return false;
    bars[0] = {{f.bars[0], uint64_t(f.bars[0]) + 16384}, 0, false, false, false};
    count = 1;
    return true;
}

void describe(const QueueGeometry& queues, tunix_device_request& reply) {
    const auto& g = *static_cast<const Geometry*>(queues.transport);
    reply.argument = g.caps;
    reply.sequence = g.codecs;
}

constexpr Provider provider(const DevicePolicy& policy) {
    return {.driver_class = DriverClass::audio,
            .driver_path = "/usr/libexec/drivers/hda-drv",
            .policy = &policy,
            .register_bytes = 4096,
            .kernel_pages = 1,
            .quiescent = quiescent,
            .readback = readback,
            .drain = drain,
            .sanitize = sanitize,
            .mask = mask,
            .arm = arm,
            .ack = clear,
            .pending = pending,
            .clear = clear,
            .start_io = start_io,
            .nic_info = nullptr,
            .private_dma_pages = 1,
            .discover_queues = discover,
            .drain_clears_configuration = true,
            .transport_bytes = sizeof(Geometry),
            .latched_irq = true,
            .emulator_bars = emulator_bars,
            .audio_control = command_io,
            .audio_info = describe};
}

constexpr auto ich6 = provider(audio::ich6);
constexpr auto ich9 = provider(audio::ich9);
} // namespace

const Provider& hda_provider(const DevicePolicy& policy) {
    return &policy == &audio::ich6 ? ich6 : ich9;
}
} // namespace kernel::device
