// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_provider.hpp>
#include <kernel/nic_info.hpp>
#include <new>
#include <kernel/debug.hpp>
#include <kernel/nic_policy.hpp>
#include <kernel/virtio_pci.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/smp.hpp>
#include <kernel/virtual_memory.hpp>

namespace kernel::device {
namespace {
// Modern-only QEMU provider. Acquisition verifies this layout before the first
// MMIO write. All common-register selectors are serialized by the grant's
// transition mutex; interrupt callbacks touch only ISR/message masking.
volatile uint8_t& byte(volatile uint32_t* r, unsigned offset) {
    return reinterpret_cast<volatile uint8_t*>(r)[offset];
}

volatile uint16_t& half(volatile uint32_t* r, unsigned offset) {
    return reinterpret_cast<volatile uint16_t*>(r)[offset / 2];
}

void address(volatile uint32_t* r, unsigned offset, uint64_t value) {
    r[offset / 4] = uint32_t(value);
    r[offset / 4 + 1] = uint32_t(value >> 32);
}

bool quiescent(volatile uint32_t* r) {
    const auto status = byte(r, 20);
    return status != 255 && !(status & (4 | 64 | 128));
}

bool readback(volatile uint32_t* r) {
    asm volatile("mfence" ::: "memory");
    const auto value = byte(r, 20);
    asm volatile("mfence" ::: "memory");
    return value != 255;
}

bool drain(volatile uint32_t* r) {
    byte(r, 20) = 0;
    const auto deadline = clock::now() + 2000000000;
    do {
        if (!byte(r, 20))
            return true; // Device reset acknowledgement retires DMA.
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}

uint64_t offered_features(volatile uint32_t* r) {
    r[0] = 0;
    const uint64_t low = r[1];
    r[0] = 1;
    return low | (uint64_t(r[1]) << 32);
}

bool accept_features(volatile uint32_t* r, uint64_t features) {
    byte(r, 20) = 1;
    byte(r, 20) = 3;
    r[2] = 0;
    r[3] = uint32_t(features);
    r[2] = 1;
    r[3] = uint32_t(features >> 32);
    byte(r, 20) = 11;
    return byte(r, 20) == 11;
}

namespace wire = tunix::virtio_net;
constexpr unsigned control_depth = 2; // One command plus its status descriptor.
constexpr auto control_ring = wire::RingLayout::for_depth(control_depth);
constexpr size_t command_offset = control_ring.bytes;
constexpr size_t response_offset = command_offset + 4;
static_assert(response_offset < wire::control_bytes);

struct QueuePairs {
    unsigned pairs, rx_depth, tx_depth;
    size_t pair_bytes;
};

bool discover_queues(volatile uint32_t* r, QueueGeometry& geometry) {
    constexpr unsigned override = TUNIX_NIC_QUEUE_PAIRS;
    static_assert(override <= wire::maximum_pairs);
    unsigned requested = override ? override : smp::online_count();
    if (requested > wire::maximum_pairs)
        requested = wire::maximum_pairs;

    // Firmware may have reduced queue sizes or left queue_enable set.
    // Reset under default-deny and negotiate features before reading the
    // maxima. QEMU only exposes all data queues after negotiating MQ.
    virtio::Features features;
    if (!drain(r) ||
        !virtio::negotiate(offered_features(r), half(r, 0x2008), requested, features) ||
        !accept_features(r, features.accepted) || half(r, 18) < 2 * features.pairs) {
        KLOG(error, "virtio-net", "queue discovery failed status=%u queues=%u requested=%u",
             uint64_t(byte(r, 20)), uint64_t(half(r, 18)), uint64_t(requested));
        return false;
    }

    unsigned depths[]{wire::split_maximum_depth, wire::split_maximum_depth};
    for (unsigned q = 0; q < 2 * features.pairs; ++q) {
        half(r, 22) = q;
        const unsigned depth = half(r, 24);
        const auto enabled = half(r, 28);
        const auto notify = half(r, 30);
        if (!wire::valid_depth(depth) || enabled || notify != q) {
            KLOG(error, "virtio-net", "bad queue=%u depth=%u enabled=%u notify=%u", uint64_t(q),
                 uint64_t(depth), uint64_t(enabled), uint64_t(notify));
            return false;
        }
        if (depth < depths[q % 2])
            depths[q % 2] = depth;
    }
    // This provider gives all pairs one stride. Use the smallest advertised
    // limit in each direction so heterogeneous queue maxima remain valid.
    const auto layout = wire::PairLayout::for_depths(depths[0], depths[1]);
    if (!layout.bytes ||
        __builtin_mul_overflow(size_t(features.pairs), size_t(layout.bytes), &geometry.queue_bytes))
        return false;
    new (geometry.transport) QueuePairs{features.pairs, depths[0], depths[1], layout.bytes};
    return drain(r);
}

// Only the kernel maps the arena's trailing control page. This excludes CPU
// aliases, not descriptor-directed DMA by the device owner: the driver controls
// DMA throughout its own bounded arena. Only MQ is negotiated among control
// features; malformed commands cannot expand queue addresses or IOMMU authority.
// Never trust an acknowledgement as proof that DMA has retired.
bool configure_queue(volatile uint32_t* r, unsigned q, unsigned depth, uint64_t base,
                     unsigned available, unsigned used, bool interrupt) {
    half(r, 22) = q;
    if (half(r, 24) < depth || half(r, 28) || half(r, 30) != q ||
        q >= tunix::virtio_net::notify_slots)
        return false;
    half(r, 24) = depth;
    half(r, 26) = interrupt ? 0 : 0xffff;
    if (half(r, 26) != (interrupt ? 0 : 0xffff))
        return false;
    address(r, 32, base);
    address(r, 40, base + available);
    address(r, 48, base + used);
    half(r, 28) = 1;
    return half(r, 24) == depth && half(r, 28) == 1;
}

bool sanitize(volatile uint32_t* r, uint64_t control_frame, const QueueGeometry& geometry) {
    if (!drain(r))
        return false;
    if (!control_frame)
        return true; // Firmware handoff: reset only, no grant yet.
    const auto& queues = *static_cast<const QueuePairs*>(geometry.transport);
    const unsigned count = queues.pairs;
    const auto layout = wire::PairLayout::for_depths(queues.rx_depth, queues.tx_depth);
    if (!layout.bytes || layout.bytes != queues.pair_bytes)
        return false;

    virtio::Features features;
    if (!virtio::negotiate(offered_features(r), half(r, 0x2008), count, features) ||
        features.pairs != count || !accept_features(r, features.accepted) ||
        half(r, 18) < count * 2)
        return false;
    half(r, 16) = 0xffff; // No configuration-change vector in this bounded profile.
    for (unsigned pair = 0; pair < count; ++pair) {
        const auto base = 0x1000 + pair * layout.bytes;
        if (!configure_queue(r, 2 * pair, queues.rx_depth, base, layout.receive.available,
                             layout.receive.used, true) ||
            !configure_queue(r, 2 * pair + 1, queues.tx_depth, base + layout.tx_ring,
                             layout.transmit.available, layout.transmit.used, true))
            return false;
    }
    if (features.accepted & virtio::multiqueue) {
        // The control queue follows all advertised data pairs.
        const unsigned control = 2 * half(r, 0x2008);
        if (control >= half(r, 18) ||
            !configure_queue(r, control, control_depth, 0x1000 + count * layout.bytes,
                             control_ring.available, control_ring.used, false))
            return false;
    }
    return quiescent(r);
}

void noop(volatile uint32_t*) {}

void ack(volatile uint32_t* r) {
    const uint8_t value = byte(r, 0x1000);
    (void)value;
}

bool pending(volatile uint32_t* r) {
    return (byte(r, 0x1000) & 3) != 0;
}

bool start(volatile uint32_t* r, uint64_t control_frame, const QueueGeometry& geometry) {
    const auto& queues = *static_cast<const QueuePairs*>(geometry.transport);
    const unsigned count = queues.pairs;
    if (byte(r, 20) == 15)
        return true;
    if (byte(r, 20) != 11 || !count || count > tunix::virtio_net::maximum_pairs)
        return false;
    r[2] = 0;
    if ((count > 1) != bool(r[3] & virtio::multiqueue))
        return false;
    const unsigned control = count > 1 ? 2 * half(r, 0x2008) : 0;
    if (count > 1 && (control < count * 2 || control >= tunix::virtio_net::notify_slots))
        return false;
    // Driver initialized every descriptor before this syscall. Device must not
    // consume rings before DRIVER_OK; a notify sent earlier need not be retained.
    asm volatile("mfence" ::: "memory");
    byte(r, 20) = 15;
    if (byte(r, 20) != 15)
        return false;
    if (count > 1) {
        const auto offset = count * queues.pair_bytes;
        auto* page = static_cast<volatile uint8_t*>(memory::physical_pointer({control_frame}));
        auto* words = reinterpret_cast<volatile uint16_t*>(page);

        struct Descriptor {
            uint64_t address;
            uint32_t length;
            uint16_t flags, next;
        };

        auto* descriptors = reinterpret_cast<volatile Descriptor*>(page);
        const auto base = 0x1000 + offset;
        descriptors[0].address = base + command_offset;
        descriptors[0].length = 4;
        descriptors[0].flags = 1;
        descriptors[0].next = 1;
        descriptors[1].address = base + response_offset;
        descriptors[1].length = 1;
        descriptors[1].flags = 2;
        descriptors[1].next = 0;
        auto* command = page + command_offset;
        command[0] = 4;
        command[1] = 0; // MQ / VQ_PAIRS_SET.
        command[2] = uint8_t(count);
        command[3] = uint8_t(count >> 8);
        page[response_offset] = 255;
        auto* available = words + control_ring.available / 2;
        const auto* completed = words + control_ring.used / 2;
        available[0] = 1; // No control-queue IRQ; bounded thread-context wait.
        available[2] = 0;
        asm volatile("mfence" ::: "memory");
        available[1] = 1;
        asm volatile("mfence" ::: "memory");
        half(r, 0x3000 + control * 4) = control;
        const auto deadline = clock::now() + 1000000000;
        while (!completed[1]) {
            if (clock::now() >= deadline)
                return false; // Caller must revoke, never reuse.
            thread::sleep_until(clock::now() + 1000000);
        }
        asm volatile("lfence" ::: "memory");
        auto* used = reinterpret_cast<volatile uint32_t*>(page + control_ring.used + 4);
        if (completed[1] != 1 || used[0] || used[1] != 1 || page[response_offset])
            return false;
    }
    for (unsigned q = 0; q < 2 * count; ++q)
        half(r, 0x3000 + q * 4) = q;
    return true;
}

uint64_t identity(volatile uint32_t* r) {
    uint64_t mac = 0;
    for (unsigned i = 0; i < 6; ++i)
        mac |= uint64_t(byte(r, 0x2000 + i)) << (8 * i);
    return mac;
}

bool validate_transport(const uint8_t (&config)[256], const virtio::Bar (&bars)[6],
                        unsigned msix_cap, const DevicePolicy& policy, void*) {
    virtio::Layout layout{};
    return virtio::parse(config, bars, layout, virtio::Function::network) &&
           virtio::reviewed_net_layout(layout) &&
           virtio::delegated_notify(layout, msix_cap, policy);
}

bool describe_nic(volatile uint32_t* registers, const QueueGeometry& geometry,
                  tunix_device_request& info) {
    const auto& queues = *static_cast<const QueuePairs*>(geometry.transport);
    return nic::describe(identity(registers), queues.pairs, queues.rx_depth, queues.tx_depth, info);
}

bool emulator_bars(void*, const pci::Function& f, pci::Bar* bars, size_t& count) {
    // Modern-only QEMU layout: MSI-X BAR1 and 64-bit prefetchable BAR4/5.
    // Size probing below must agree with these complete acquired extents.
    if (f.bars[0] || f.bars[2] || f.bars[3] || !f.bars[1] || (f.bars[1] & 15) ||
        (f.bars[4] & 15) != 12)
        return false;
    const auto base = (uint64_t(f.bars[5]) << 32) | (f.bars[4] & ~15ull);
    if (!base || base > UINT64_MAX - 16384)
        return false;
    bars[0] = {{f.bars[1], uint64_t(f.bars[1]) + 4096}, 1, false, false, false};
    bars[1] = {{base, base + 16384}, 4, false, true, true};
    count = 2;
    return true;
}

const Provider provider{.driver_class = DriverClass::ethernet,
                        .driver_path = "/usr/libexec/drivers/virtio-net-drv",
                        .policy = &nic::virtio_policy,
                        .register_bytes = 16384,
                        .kernel_pages = 4,
                        .quiescent = quiescent,
                        .readback = readback,
                        .drain = drain,
                        .sanitize = sanitize,
                        .mask = noop,
                        .arm = noop,
                        .ack = ack,
                        .pending = pending,
                        .clear = ack,
                        .start_io = start,
                        .nic_info = describe_nic,
                        .register_bar = 4,
                        .register_wide = true,
                        .register_prefetch = true,
                        .message_msix = true,
                        .private_dma_pages = 1,
                        .discover_queues = discover_queues,
                        .validate_transport = validate_transport,
                        .transport_bytes = sizeof(QueuePairs),
                        .transport_align = alignof(QueuePairs),
                        .emulator_bars = emulator_bars};
}

const Provider& virtio_net_provider() {
    return provider;
}
}
