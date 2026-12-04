#pragma once
#include <stddef.h>
#include <stdint.h>
#include <tunix/virtio_net_layout.hpp>

namespace kernel::device::virtio {
/** Read-only modern virtio PCI capability parser. Inputs are one stable config
 * snapshot and already claimed BAR extents. Success describes register layout;
 * it never grants mappings or establishes firmware/IOMMU ownership. */
struct Bar {
    uint64_t bytes{};
    bool memory{};
};

struct Region {
    uint32_t offset{}, bytes{};
    uint8_t bar{};
};

struct Layout {
    Region common, notify, isr, device, msix_table, msix_pending;
    uint16_t vectors{};
    uint8_t msix_capability{};
    uint32_t notify_multiplier{};
};

inline uint32_t little(const uint8_t* p, unsigned count) {
    uint32_t value = 0;
    for (unsigned i = 0; i < count; ++i)
        value |= uint32_t(p[i]) << (8 * i);
    return value;
}

inline bool overlap(Region a, Region b) {
    return a.bar == b.bar && uint64_t(a.offset) < uint64_t(b.offset) + b.bytes &&
           uint64_t(b.offset) < uint64_t(a.offset) + a.bytes;
}

enum class Function : uint16_t { network = 0x1041, gpu = 0x1050 };

inline bool parse(const uint8_t (&config)[256], const Bar (&bars)[6], Layout& output,
                  Function function = Function::network) {
    if (little(config, 2) != 0x1af4 || little(config + 2, 2) != uint16_t(function) || !(config[6] & 16) ||
        (config[14] & 127))
        return false;
    Layout result{};
    unsigned found = 0;
    uint64_t visited = 0, covered = 0;
    unsigned cursor = config[0x34];
    while (cursor) {
        if (cursor < 0x40 || cursor > 0xfc || (cursor & 3) ||
            ((visited | covered) & (uint64_t(1) << (cursor / 4))))
            return false;
        visited |= uint64_t(1) << (cursor / 4);
        const auto* c = config + cursor;
        if (c[0] == 0x11) {
            if (cursor > 244 || result.msix_capability)
                return false;
            for (unsigned word = cursor / 4; word < cursor / 4 + 3; ++word) {
                const auto bit = uint64_t(1) << word;
                if ((covered & bit) || (word != cursor / 4 && (visited & bit)))
                    return false;
                covered |= bit;
            }
            result.msix_capability = uint8_t(cursor);
            result.vectors = (little(c + 2, 2) & 0x7ff) + 1;
            const auto table = little(c + 4, 4), pending = little(c + 8, 4);
            result.msix_table = {table & ~7u, unsigned(result.vectors) * 16, uint8_t(table & 7)};
            result.msix_pending = {pending & ~7u, unsigned((result.vectors + 63) / 64) * 8,
                                   uint8_t(pending & 7)};
            const Region regions[]{result.msix_table, result.msix_pending};
            for (const auto region : regions)
                if (region.bar >= 6 || !bars[region.bar].memory ||
                    region.offset >= bars[region.bar].bytes ||
                    region.bytes > bars[region.bar].bytes - region.offset)
                    return false;
            if (overlap(result.msix_table, result.msix_pending))
                return false;
        }
        if (c[0] == 9) {
            if (c[2] < 3 || c[2] > 256 - cursor)
                return false;
            if (c[2] < 16)
                return false;
            for (unsigned word = cursor / 4; word < (cursor + c[2] + 3) / 4; ++word) {
                const auto bit = uint64_t(1) << word;
                if ((covered & bit) || (word != cursor / 4 && (visited & bit)))
                    return false;
                covered |= bit;
            }
            const unsigned type = c[3];
            if (type >= 1 && type <= 4) {
                if (found & (1u << type))
                    return false;
                const Region region{little(c + 8, 4), little(c + 12, 4), c[4]};
                if (region.bar >= 6 || !bars[region.bar].memory || !region.bytes ||
                    region.offset >= bars[region.bar].bytes ||
                    region.bytes > bars[region.bar].bytes - region.offset)
                    return false;
                if (type == 1) {
                    if (region.bytes < 56 || (region.offset & 3))
                        return false;
                    result.common = region;
                } else if (type == 2) {
                    if (c[2] < 20 || region.bytes < 2 || (region.offset & 1))
                        return false;
                    result.notify = region;
                    result.notify_multiplier = little(c + 16, 4);
                } else if (type == 3)
                    result.isr = region;
                else {
                    if (region.bytes < (function == Function::gpu ? 16u : 12u))
                        return false; // GPU config or network MAC/status/queue pairs.
                    result.device = region;
                }
                found |= 1u << type;
            }
        }
        cursor = c[1];
    }
    if (found != 30 || !result.msix_capability)
        return false;
    // A descriptor table, ISR or MSI-X table aliasing a different control
    // region changes the meaning of even a kernel-only register access.
    const Region regions[]{result.common, result.notify, result.isr, result.device,
                           result.msix_table, result.msix_pending};
    for (size_t i = 0; i < sizeof(regions) / sizeof(regions[0]); ++i)
        for (size_t j = 0; j < i; ++j)
            if (overlap(regions[i], regions[j]))
                return false;

    // A driver doorbell mapping exposes entire pages. Check in 64 bits so
    // that a region ending exactly at the 4 GiB boundary remains usable.
    const auto notify = result.notify;
    const uint64_t start = notify.offset & ~uint64_t(4095);
    const uint64_t end = (uint64_t(notify.offset) + notify.bytes + 4095) & ~uint64_t(4095);
    if (end > bars[notify.bar].bytes)
        return false;
    for (const auto region : regions) {
        if (region.bar == notify.bar && region.offset != notify.offset &&
            uint64_t(region.offset) < end && start < uint64_t(region.offset) + region.bytes)
            return false;
    }
    output = result;
    return true;
}

/** Exact modern QEMU register layout admitted by the initial handoff provider.
 * Call only after parse() proved capability chains and complete BAR bounds. */
inline bool reviewed_net_layout(const Layout& layout) {
    return layout.common.bar == 4 && !layout.common.offset && layout.common.bytes <= 4096 &&
        layout.isr.bar == 4 && layout.isr.offset == 0x1000 && layout.isr.bytes <= 4096 &&
        layout.device.bar == 4 && layout.device.offset == 0x2000 && layout.device.bytes <= 4096 &&
        layout.notify.bar == 4 && layout.notify.offset == 0x3000 && layout.notify.bytes == 4096 &&
        layout.notify_multiplier == 4 && layout.msix_table.bar == 1 &&
        !layout.msix_table.offset && layout.msix_table.bytes <= 4096 &&
        layout.msix_pending.bar == 1 &&
        uint64_t(layout.msix_pending.offset) + layout.msix_pending.bytes <= 4096;
}

/** QEMU virtio-vga, default software 2D profile. Its VGA registers occupy
 * the start of BAR2. Only the aligned notify page may reach the driver. */
inline bool reviewed_gpu_layout(const Layout& l) {
    return l.common.bar == 2 && l.common.offset == 0x1000 && l.common.bytes <= 0x800 &&
           l.isr.bar == 2 && l.isr.offset == 0x1800 && l.isr.bytes <= 0x800 &&
           l.device.bar == 2 && l.device.offset == 0x2000 && l.device.bytes <= 4096 &&
           l.notify.bar == 2 && l.notify.offset == 0x3000 && l.notify.bytes == 4096 &&
           l.notify_multiplier == 4 && l.msix_table.bar == 4 && !l.msix_table.offset &&
           l.msix_table.bytes <= 4096 && l.msix_pending.bar == 4 &&
           uint64_t(l.msix_pending.offset) + l.msix_pending.bytes <= 4096;
}

inline bool notify_offset(const Layout& layout, uint16_t queue_offset, uint32_t& output) {
    const uint64_t offset = uint64_t(queue_offset) * layout.notify_multiplier;
    if (offset & 1 || offset > layout.notify.bytes || layout.notify.bytes - offset < 2)
        return false;
    output = uint32_t(offset);
    return true;
}

constexpr uint64_t modern = uint64_t(1) << 32, platform = uint64_t(1) << 33, mac = uint64_t(1) << 5,
                   status = uint64_t(1) << 16, control_queue = uint64_t(1) << 17,
                   multiqueue = uint64_t(1) << 22;

struct Features {
    uint64_t accepted{};
    unsigned pairs{};
};

/** No checksum/GSO/hash metadata is trusted by this initial software-checksum
 * profile. ACCESS_PLATFORM is mandatory: negotiated DMA uses protected IOVAs.
 * Single queue remains a deliberate fallback when MQ/CTRL_VQ are unavailable. */
inline bool negotiate(uint64_t offered, unsigned maximum, unsigned requested, Features& out) {
    constexpr auto required = modern | platform | mac;
    if ((offered & required) != required || !requested || requested > tunix::virtio_net::maximum_pairs)
        return false;
    Features result{required | (offered & status), 1};
    if ((offered & (control_queue | multiqueue)) == (control_queue | multiqueue)) {
        if (!maximum || maximum > 0x8000)
            return false;
        if (requested > 1 && maximum > 1 && maximum <= tunix::virtio_net::maximum_pairs) {
            result.accepted |= control_queue | multiqueue;
            result.pairs = maximum < requested ? maximum : requested;
        }
    }
    out = result;
    return true;
}
}
