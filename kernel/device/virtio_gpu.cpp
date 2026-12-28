// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/drivers/virtio_vga.hpp>
#include <tunix/device.h>
#include <kernel/clock.hpp>
#include <new>
#include <kernel/device_provider.hpp>
#include <kernel/memory.hpp>
#include <kernel/thread.hpp>
#include <kernel/virtio_gpu.hpp>
#include <kernel/virtio_gpu_policy.hpp>
#include <tunix/virtio_gpu_layout.hpp>

namespace kernel::device {
namespace {
// Discovery data remains immutable across grant restarts.
struct Transport {
    virtio::Layout layout;

    struct {
        unsigned depth, doorbell, scanouts;
        bool edid;
        size_t arena_bytes;
        uint32_t capsets;
    } display;
};

static_assert(__has_trivial_destructor(Transport));

// These offsets are admitted by reviewed_gpu_layout before the first write.
struct Registers {
    volatile uint8_t* base;

    explicit Registers(volatile uint32_t* bar)
        : base(reinterpret_cast<volatile uint8_t*>(bar) + 0x1000) {}

    uint8_t read8(unsigned i) const {
        return base[i];
    }

    uint16_t read16(unsigned i) const {
        return *reinterpret_cast<volatile uint16_t*>(base + i);
    }

    uint32_t read32(unsigned i) const {
        return *reinterpret_cast<volatile uint32_t*>(base + i);
    }

    void write8(unsigned i, uint8_t v) {
        base[i] = v;
    }

    void write16(unsigned i, uint16_t v) {
        *reinterpret_cast<volatile uint16_t*>(base + i) = v;
    }

    void write32(unsigned i, uint32_t v) {
        *reinterpret_cast<volatile uint32_t*>(base + i) = v;
    }
};

bool drain(volatile uint32_t* bar) {
    Registers r(bar);
    r.write8(20, 0);
    const auto deadline = clock::now() + 2000000000;
    do {
        if (!r.read8(20))
            return true;
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}

bool discover(volatile uint32_t* bar, QueueGeometry& geometry) {
    Registers r(bar);
    virtio::gpu::Control control;
    auto& transport = *static_cast<Transport*>(geometry.transport);
    const auto& layout = transport.layout;
    if (!drain(bar) ||
        !virtio::gpu::prepare(r, layout, tunix::virtio::split_maximum_depth, control, true))
        return false;
    const auto scanouts = bar[(layout.device.offset + 8) / 4];
    if (!scanouts || scanouts > 16)
        return false;
    const uint32_t capsets = control.has_virgl ? bar[(layout.device.offset + 12) / 4] : 0;
    const auto queue = tunix::virtio_gpu::private_bytes(control.depth, capsets != 0);
#if TUNIX_SELF_TESTS
    // G2's private fixed-size test fronts share the initial DMA mapping.
    const auto fixtures = tunix::virtio::align(65 * 64 * 4, 4096) +
                          tunix::virtio::align(80 * 48 * 4, 4096) + 2 * 4096;
#else
    constexpr uint64_t fixtures = 0;
#endif
    transport.display = {control.depth,    control.doorbell, scanouts,
                         control.has_edid, queue + fixtures, capsets};
#ifdef TUNIX_RENDER_REFERENCE_TEST
    // A separate test image reuses only PCI bootstrap and reset. Exercise
    // renderer admission with no scanout, DMA loans, or aperture to rely on.
    if (capsets)
        return false;
    geometry.queue_bytes = queue + fixtures;
    geometry.render.allocations = true;
#else
    geometry.surfaces = {queue + fixtures, queue};
    geometry.render.allocations = geometry.render.dma = capsets != 0;
    if (control.has_blobs && capsets) {
        // RESOURCE_MAP_BLOB reports one cache type per resource. These are
        // the mappings supported by this virtio transport.
        geometry.render.aperture = {
            layout.host_base, layout.host_bytes, layout.host_bar,
            RenderAperture::write_back | RenderAperture::write_combining | RenderAperture::uncached};
    }
#endif
    return drain(bar);
}

bool sanitize(volatile uint32_t* bar, uint64_t frame, const QueueGeometry& geometry) {
    if (!drain(bar))
        return false;
    if (!frame)
        return true;
    Registers r(bar);
    const auto& transport = *static_cast<const Transport*>(geometry.transport);
    const auto& d = transport.display;
    const auto& layout = transport.layout;
    virtio::gpu::Control control;
    return virtio::gpu::prepare(r, layout, d.depth, control, true) &&
           (control.has_virgl ? bar[(layout.device.offset + 12) / 4] : 0) == d.capsets &&
           control.depth == d.depth && control.doorbell == d.doorbell &&
           control.has_edid == d.edid &&
           (control.has_blobs && d.capsets) == bool(geometry.render.aperture.bytes) &&
           virtio::gpu::bind(r, layout, control, gpu::virtio_policy.limits.iova.begin,
                             d.arena_bytes, 0);
}

bool start(volatile uint32_t* bar, uint64_t, const QueueGeometry&) {
    Registers r(bar);
    if (r.read8(20) != 11)
        return false;
    asm volatile("mfence" ::: "memory");
    r.write8(20, 15);
    return r.read8(20) == 15;
}

bool idle(volatile uint32_t* bar) {
    return Registers(bar).read8(20) == 0;
}

bool readback(volatile uint32_t* bar) {
    return Registers(bar).read8(20) != 255;
}

bool pending(volatile uint32_t* bar) {
    return Registers(bar).read8(0x800) & 3;
}

void ack(volatile uint32_t* bar) {
    (void)pending(bar);
}

void noop(volatile uint32_t*) {}

bool validate_transport(const uint8_t (&config)[256], const virtio::Bar (&bars)[6],
                        unsigned msix_cap, const DevicePolicy& policy, void* storage) {
    virtio::Layout layout{};
    if (!virtio::parse(config, bars, layout, virtio::Function::gpu) ||
        !virtio::reviewed_gpu_layout(layout) || !virtio::delegated_notify(layout, msix_cap, policy))
        return false;
    if (storage)
        (new (storage) Transport{})->layout = layout;
    return true;
}

void describe_gpu(const QueueGeometry& geometry, tunix_device_request& request) {
    const auto& display = static_cast<const Transport*>(geometry.transport)->display;
    request.argument = display.depth;
    request.sequence = display.doorbell;
    request.bytes = display.scanouts;
    request.flags = display.edid;
    request.mapping[1] = display.capsets;
    request.mapping[0] = gpu::virtio_policy.limits.dma_bytes;
}

// Virtio GPU device configuration, events_read and events_clear. This
// BAR also contains transport state so only the kernel touches it. The
// userspace driver owns GET_DISPLAY_INFO and all connector decisions.
bool take_display_change(volatile uint32_t* bar, const QueueGeometry& geometry) {
    const auto& transport = *static_cast<const Transport*>(geometry.transport);
    auto* events = bar + transport.layout.device.offset / sizeof(uint32_t);
    constexpr uint32_t display = 1; // VIRTIO_GPU_EVENT_DISPLAY
    if (!(events[0] & display))
        return false;
    events[1] = display;
    return true;
}

const Provider provider{DriverClass::graphics,
                        "/usr/libexec/drivers/virtio-gpu-drv",
                        &gpu::virtio_policy,
                        16384,
                        4,
                        idle,
                        readback,
                        drain,
                        sanitize,
                        noop,
                        noop,
                        ack,
                        pending,
                        ack,
                        start,
                        nullptr,
                        2,
                        true,
                        true,
                        true,
                        0,
                        discover,
                        true,
                        nullptr,
                        validate_transport,
                        describe_gpu,
                        sizeof(Transport),
                        alignof(Transport),
                        display::virtio_vga::requested,
                        display::virtio_vga::acquire,
                        false,
                        false,
                        nullptr,
                        nullptr,
                        take_display_change};
}

const Provider& virtio_gpu_provider() {
    return provider;
}
}
