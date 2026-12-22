// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_allocation.hpp>
#if TUNIX_PCI_BOOT_ALLOCATE
#include <kernel/pci_allocation_io.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/pci_catalog.hpp>
#include <kernel/acpi.hpp>
#include <kernel/acpi_namespace.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/fw_cfg.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/debug.hpp>

namespace kernel::pci {
namespace {
constexpr uint64_t owner = 0x100000000ull;
AllocationState state;
constinit AllocationPlan plan{};
device::ResourceToken backing;

bool write(void* context, Address a, uint16_t offset, unsigned width, uint32_t value) {
    // The provider holds all segment-one configuration identities for this
    // transaction. No generic writable transport escapes to inventory callers.
    if (a.segment != 1 || a.function || a.device != (a.bus ? 0 : 3) || a.bus > 1 ||
        !((offset == 4 && width == 2 && !(value & 4)) ||
          (a.bus == 1 && offset == 0x10 && width == 4) ||
          (!a.bus && ((width == 4 && (offset == 0x18 || offset == 0x20 || offset == 0x24 ||
                                      offset == 0x28 || offset == 0x2c || offset == 0x30)) ||
                      (width == 2 && offset == 0x1c)))))
        return false;
    uint32_t ignored;
    if (!EcamTransport::read(context, a, offset, width, ignored))
        return false;
    const auto& transport = *static_cast<EcamTransport*>(context);
    auto* p = static_cast<uint8_t*>(transport.mapping.base) + offset;
    if (width == 2)
        *reinterpret_cast<volatile uint16_t*>(p) = value;
    else
        *reinterpret_cast<volatile uint32_t*>(p) = value;
    asm volatile("" : : : "memory");
    if (!a.bus && offset == 0x18) {
        // Routing the reset child bus is the first publication. Before touching
        // any endpoint BAR or enabling decoding, verify the complete newly
        // reachable bus against the handoff contract. Unexpected functions leave
        // the bus claim retained and the transaction in published uncertainty.
        for (unsigned dev = 0; dev < 32; ++dev) {
            for (unsigned fn = 0; fn < 8; ++fn) {
                uint32_t identity;
                if (!EcamTransport::read(context, {1, 1, uint8_t(dev), uint8_t(fn)}, 0, 4,
                                         identity) ||
                    ((dev == 0 && fn == 0) ? identity != 0x11e81234
                                           : (identity & 0xffff) != 0xffff)) {
                    return false;
                }
            }
        }
    }
    return true;
}
}

bool allocate_boot_resources() {
    // Only an explicit QEMU/KVM launch can select this fixture. Model identities
    // corroborate the host assertion; they are not physical hardware attestation.
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 31)))
        return false;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x40000000), "c"(0));
    if (b != 0x4b4d564b || c != 0x564b4d56 || d != 0x4d)
        return false;
    const firmware::FwCfg fw{
        nullptr,
        [](void*, uint16_t key) {
            asm volatile("outw %0,%1" : : "a"(key), "Nd"(uint16_t(0x510)) : "memory");
        },
        [](void*) { return x86::in8(0x511); }};
    if (!firmware::q35_allocation_profile(fw))
        return false;
    KLOG(debug, "pci-allocate", "launch profile accepted");
    const auto& roots = acpi::namespace_roots();
    const auto& io = acpi::platform().io;
    const acpi::NamespaceRoot* root = nullptr;
    for (size_t i = 0; i < roots.count; ++i)
        if (roots.roots[i].segment == 1) {
            if (root)
                return false;
            root = &roots.roots[i];
        }
    const auto* ecam = ecam_for_bus(io.ecam, io.ecam_count, 1, 0);
    if (!root || root->first_bus || root->last_bus != 15 || !ecam || ecam->base != 0x50000000 ||
        ecam->first_bus || ecam->last_bus != 15)
        return false;
    AllocationAperture aperture{{0x40000000, 0x50000000}, AllocationSpace::memory};
    bool window = false;
    for (size_t i = 0; i < root->window_count; ++i) {
        const auto& w = root->windows[i];
        if (w.space == acpi::ResourceSpace::memory && w.range.begin == aperture.range.begin &&
            w.range.end == aperture.range.end && w.producer)
            window = true;
    }
    if (!window)
        return false;
    KLOG(debug, "pci-allocate", "namespace and aperture accepted");
    // The reviewed model has one reset root port, a reset EDU behind it and
    // the optional AMD unit control function. Segment-one memory is excluded
    // from the primary firmware aperture.
    // Unknown devices anywhere on the root bus refuse this handoff.
    EcamTransport transport{io.ecam, io.ecam_count};
    Config config{&transport, EcamTransport::read, 4096};
    bool okay = true;
    for (unsigned dev = 0; dev < 32 && okay; ++dev)
        for (unsigned fn = 0; fn < 8 && okay; ++fn) {
            uint32_t identity = 0;
            okay = config.read(config.context, {1, 0, uint8_t(dev), uint8_t(fn)}, 0, 4, identity) &&
                   ((dev == 3 && !fn)                      ? identity == 0x000c1b36
                    : (dev == 19 && !fn && io.ivrs.length) ? identity == 0x14191022
                                                           : (identity & 0xffff) == 0xffff);
            if (!okay)
                KLOG(debug, "pci-allocate", "root refusal device=%u function=%u identity=%x",
                     uint64_t(dev), uint64_t(fn), uint64_t(identity));
        }
    KLOG(debug, "pci-allocate", "root inventory accepted=%u", uint64_t(okay));
    AllocationNode nodes[2]{};
    nodes[0].device = 3;
    nodes[0].bridge = true;
    nodes[1].parent = 0;
    nodes[1].count = 1;
    nodes[1].bars[0] = {0x100000, 0, AllocationSpace::memory, false};
    const AllocationIdentity identities[]{{0x000c1b36, 1}, {0x11e81234, 0}};
    okay = okay && plan_allocation(1, 0, 1, 15, nodes, 2, &aperture, 1, nullptr, 0, plan);
    if (okay) {
        // Claim the root port and the entire downstream configuration/bus interval before
        // exposing a previously unrouted child. Claims survive every later error.
        okay =
            device::reserve_ownership({device::SpaceKind::configuration, 1}, {24, 25}, owner) &&
            device::reserve_ownership({device::SpaceKind::configuration, 1}, {256, 4096}, owner) &&
            device::reserve_ownership({device::SpaceKind::bus, 1}, {1, 16}, owner) &&
            device::reserve_ownership({device::SpaceKind::memory, 0}, plan.nodes[0].windows[1],
                                      owner);
    }
    KLOG(debug, "pci-allocate", "plan/claims accepted=%u", uint64_t(okay));
    if (okay)
        okay = program_allocation({config, write}, nodes, identities, plan, state);
    if (okay) {
        // All decoders now use the verified plan. Confirm the actual device and
        // idle state through its newly assigned MMIO, with DMA still disabled.
        auto mapping = memory::map_device({plan.nodes[1].bars[0].begin}, 1);
        if (!mapping.base)
            okay = false;
        else {
            const auto* words = static_cast<volatile uint32_t*>(mapping.base);
            okay =
                words[0] == 0x010000ed && !words[0x20 / 4] && !words[0x24 / 4] && !words[0x98 / 4];
            if (!memory::unmap_device(mapping))
                debug::panic("pci-allocate", "MMIO retirement failed");
        }
    }
    if (!transport.release())
        debug::panic("pci-allocate", "configuration retirement failed");
    if (!okay && state != AllocationState::untouched)
        debug::panic("pci-allocate", "programming uncertain; configuration and extents retained");
    if (okay)
        KLOG(info, "pci-allocate",
             "segment=1 bridge buses=1..1 BAR=%x idle readback verified BME=off",
             plan.nodes[1].bars[0].begin);
    return okay;
}

bool claim_boot_allocations() {
    if (state != AllocationState::configured || !platform_catalog().epoch)
        return false;
    const auto& inventory = platform_inventory();
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (f.address == plan.nodes[1].address) {
            if (f.vendor != 0x1234 || f.device_id != 0x11e8 ||
                f.bars[0] != plan.nodes[1].bars[0].begin ||
                !reserve_platform_resource(i, device::SpaceKind::memory, plan.nodes[1].bars[0],
                                           owner, backing))
                return false;
            KLOG(info, "pci-allocate", "final catalog epoch=%u resource claim retained; grants=0",
                 platform_catalog().epoch);
            return true;
        }
    }
    return false;
}
}
#else
namespace kernel::pci {
bool allocate_boot_resources() {
    return true;
}

bool claim_boot_allocations() {
    return true;
}
}
#endif
