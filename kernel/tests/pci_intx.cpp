// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi.hpp>
#include <kernel/pci_intx_test.hpp>
#include <kernel/pci_intx.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/irq_shared.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/console.hpp>

namespace kernel::pci {
namespace {
struct Source {
    volatile uint32_t* registers = nullptr;
    volatile uint16_t* command = nullptr;
    memory::DeviceMapping configuration;
    irq::SharedToken token;
    uint64_t deliveries = 0;
};

Source sources[2]; // Keep source/context mappings through every failure path.

bool dispatch(void* pointer) {
    auto& s = *static_cast<Source*>(pointer);
    const auto pending = s.registers[0x24 / 4];
    if (!pending)
        return false;
    s.registers[0x64 / 4] = pending;
    (void)s.registers[0x24 / 4];
    ++s.deliveries;
    return true;
}

bool wait(unsigned index, uint64_t expected) {
    const auto deadline = clock::now() + 1000000000;
    do {
        {
            x86::IrqGuard guard;
            if (sources[index].deliveries == expected)
                return true;
        }
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}
}

bool test_shared_intx(Config config, const Inventory& inventory, const Function* const functions[2],
                      const memory::DeviceMapping devices[2]) {
    IntxRoute routes[2];
    const auto& io = acpi::platform().io;
    for (unsigned i = 0; i < 2; ++i) {
        const auto& f = *functions[i];
        const auto index = size_t(&f - inventory.functions.data);
        if (!resolve_intx(inventory, config, index, routes[i]))
            return false;
        console::printf("pci-intx: resolved segment=%u bus=%u device=%u GSI=%u low=%u\n",
                        uint64_t(f.address.segment), uint64_t(f.address.bus),
                        uint64_t(f.address.device), uint64_t(routes[i].gsi),
                        uint64_t(routes[i].low));
        const auto* ecam = ecam_for_bus(io.ecam, io.ecam_count, f.address.segment, f.address.bus);
        uint64_t physical;
        if (!ecam || !ecam_address(*ecam, f.address, 0, 4, physical))
            return false;
        auto& s = sources[i];
        s.configuration = memory::map_device({physical}, 1);
        if (!s.configuration.base)
            return false;
        s.command =
            reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(s.configuration.base) + 4);
        s.registers = static_cast<volatile uint32_t*>(devices[i].base);
        // Earlier MSI tests retired their messages. Keep BME disabled; EDU's
        // explicit interrupt doorbell performs no DMA and its status is idle.
        if ((*s.command & 4) || s.registers[0x24 / 4])
            return false;
        if (!irq::subscribe(routes[i].gsi, routes[i].low, dispatch, &s, s.token) ||
            !irq::enable_shared(s.token, true))
            return false;
        *s.command &= ~0x400u;
        (void)*s.command;
    }
    if (routes[0].gsi != routes[1].gsi || routes[0].low != routes[1].low)
        return false;
    {
        x86::IrqGuard guard;
        sources[0].registers[0x60 / 4] = 1;
        sources[1].registers[0x60 / 4] = 2;
    }
    if (!wait(0, 1) || !wait(1, 1))
        return false;
    const auto stale = sources[0].token;
    *sources[0].command |= 0x400;
    (void)*sources[0].command;
    if (!irq::unsubscribe(stale) || irq::enable_shared(stale, true))
        return false;
    sources[1].registers[0x60 / 4] = 4;
    if (!wait(1, 2) || !wait(0, 1))
        return false;
    *sources[1].command |= 0x400;
    (void)*sources[1].command;
    if (!irq::unsubscribe(sources[1].token))
        return false;
    // New subscriber must survive delayed vectors while old tokens stay stale.
    if (!irq::subscribe(routes[0].gsi, routes[0].low, dispatch, &sources[0], sources[0].token) ||
        irq::enable_shared(stale, true) || !irq::enable_shared(sources[0].token, true))
        return false;
    *sources[0].command &= ~0x400u;
    sources[0].registers[0x60 / 4] = 8;
    if (!wait(0, 2))
        return false;
    *sources[0].command |= 0x400;
    (void)*sources[0].command;
    if (!irq::unsubscribe(sources[0].token))
        return false;
    for (auto& s : sources)
        if (!memory::unmap_device(s.configuration))
            return false;
    console::write(
        "pci-intx: shared remapped delivery, peer removal, stale tokens and rebind passed\n");
    return true;
}
}
