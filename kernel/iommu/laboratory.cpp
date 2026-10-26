#include <kernel/device_runtime.hpp>
#include <kernel/device_provider.hpp>
#include <kernel/iommu_laboratory.hpp>
#include <kernel/iommu.hpp>
#include <kernel/iommu_interrupt_test.hpp>
#include <kernel/acpi.hpp>
#include <kernel/pci_laboratory.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/device_ownership.hpp>

namespace kernel::iommu {
namespace {
// The explicit two-device fixture supports at most two firmware-derived units.
Engine engines[2];
Engine* units[2]{};
size_t engine_count = 0;
constinit TakeoverPlan takeover;
Domain domains[2];
memory::DeviceMapping devices[2];
uint64_t backing[3];

struct Work {
    pci::Config config;
    const pci::Inventory* inventory;
    const acpi::Ecam* ecam;
    bool success;
};

bool reviewed_target(const pci::Function& f) {
    return (f.vendor == 0x1234 && f.device_id == 0x11e8) ||
           (TUNIX_NIC_LAB && device::reviewed_provider(f));
}

bool command(const acpi::Ecam& ecam, const pci::Function& f, bool master) {
    uint64_t physical;
    if (!pci::ecam_address(ecam, f.address, 4, 2, physical) || (master && !reviewed_target(f))) {
        return false;
    }
    auto mapping = memory::map_device({physical & ~4095ull}, 1);
    if (!mapping.base) {
        return false;
    }
    auto* value =
        reinterpret_cast<volatile uint16_t*>(reinterpret_cast<uintptr_t>(mapping.base) + 4);
    const uint16_t desired = (*value & ~4u) | (master ? 4 : 0);
    *value = desired;
    const bool okay = *value == desired;
    return memory::unmap_device(mapping) && okay;
}

bool handoff_platform(void* context, const Scope&) {
    const auto& work = *static_cast<Work*>(context);
    // Explicit emulator proof only: this fixture has no SMM/autonomous platform
    // DMA. Keep the identity check here, never in the general takeover planner.
    uint32_t host;
    return work.config.read(work.config.context, {0, 0, 0, 0}, 0, 4, host) && host == 0x29c08086;
}

bool handoff_function(void* context, size_t i, const pci::Function& f, const Scope& scope) {
    auto& work = *static_cast<Work*>(context);
    const auto& inventory = *work.inventory;
    const bool chipset = f.vendor == 0x8086 &&
                         (f.device_id == 0x29c0 || f.device_id == 0x2918 || f.device_id == 0x2930);
    const bool bridge = (f.header & 0x7f) == 1;
    const bool display = f.vendor == 0x1234 && f.device_id == 0x1111;
    const bool unit = f.vendor == 0x1022 && f.device_id == 0x1419;
    const bool sata = f.vendor == 0x8086 && f.device_id == 0x2922;
    if (unit) {
        // OVMF can leave the emulated IOMMU PCI command's BME bit set even
        // though its engine is stopped. Verify the stopped state before this
        // fixture retires BME; never overwrite an active firmware engine.
        if (scope.vendor != Vendor::amd || !scope.registers) {
            return false;
        }
        auto mapping = memory::map_device({scope.registers}, 1);
        if (!mapping.base) {
            return false;
        }
        const auto* registers = static_cast<volatile uint64_t*>(mapping.base);
        const bool stopped = registers[0x18 / 8] == 0;
        if (!memory::unmap_device(mapping) || !stopped) {
            return false;
        }
    } else if (sata) {
        // QEMU ICH9 AHCI: boot firmware must have no queued commands. This
        // is a bounded handoff check, not a storage driver or reset claim.
        const uint64_t base = f.bars[5] & ~15u;
        if (!base || (base & 4095) || !pci::claim_fixture_controller(inventory, i, base, 4096)) {
            return false;
        }
        auto mapping = memory::map_device({base}, 1);
        if (!mapping.base) {
            return false;
        }
        auto* reg = static_cast<volatile uint32_t*>(mapping.base);
        const auto ports = reg[0xc / 4];
        bool idle = !(reg[4 / 4] & 1); // HBA reset not in progress.
        for (unsigned p = 0; p < 6; ++p) {
            if (ports & (1u << p)) {
                const unsigned offset = (0x100 + p * 0x80) / 4;
                idle &= reg[offset + 0x34 / 4] == 0 && reg[offset + 0x38 / 4] == 0;
            }
        }
        idle &= !(ports & ~63u);
        if (!memory::unmap_device(mapping) || !idle) {
            return false;
        }
    } else if (!chipset && !bridge && !display && !unit && !reviewed_target(f)) {
        console::printf("iommu: unsupported handoff device=%x:%x\n", uint64_t(f.vendor),
                        uint64_t(f.device_id));
        return false;
    }
    // The laboratory's known chipset retains firmware configuration leases;
    // this procedure is a fixture-specific handoff, not general physical policy.
    // Reserve candidate/path configuration, including ACS/bridge routing, against
    // later AML access. Chipset functions keep their firmware claims and are not
    // grantable. Reusing the acquisition owner preserves prior EDU claims.
    const uint64_t requester =
        (uint64_t(f.address.bus) << 8) | (uint64_t(f.address.device) << 3) | f.address.function;
    if ((bridge || reviewed_target(f)) &&
        !device::reserve_ownership({device::SpaceKind::configuration, f.address.segment},
                                   {requester, requester + 1}, i + 2)) {
        return false;
    }
    if (!command(*work.ecam, f, false))
        return false;
    return true;
}

bool transfer(unsigned device, uint64_t iova, bool to_memory, uint64_t bytes = 256) {
    auto* reg = static_cast<volatile uint64_t*>(devices[device].base);
    if (reg[0x98 / 8] & 1) {
        return false;
    }
    reg[0x80 / 8] = to_memory ? 0x40000 : iova;
    reg[0x88 / 8] = to_memory ? iova : 0x40000;
    reg[0x90 / 8] = bytes;
    reg[0x98 / 8] = to_memory ? 3 : 1; // No interrupt request in D3.
    const auto deadline = clock::now() + 2000000000;
    do {
        if (!(reg[0x98 / 8] & 1)) {
            return true;
        }
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}

bool fault(unsigned device, uint64_t address) {
    Fault records[16];
    size_t count;
    if (!units[device]->faults(records, 16, count) || !count) {
        console::write("iommu: expected fault absent or engine unhealthy\n");
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        console::printf("iommu: fault source=%x expected=%x address=%x reason=%u\n",
                        uint64_t(records[i].requester), uint64_t(domains[device].requester),
                        records[i].address, uint64_t(records[i].reason));
        if (records[i].requester != domains[device].requester ||
            (records[i].address & ~4095ull) != address) {
            return false;
        }
    }
    return true;
}

bool run(Work& work) {
    size_t targets[2], count = 0;
    Scope scopes[2];
    const auto& inventory = *work.inventory;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (!reviewed_target(f)) {
            continue;
        }
        if (count == 2 || f.capabilities[pci::ats] || f.capabilities[pci::pasid] ||
            f.capabilities[pci::pri] || f.ambiguous_capabilities) {
            return false;
        }
        const auto error = resolve(acpi::platform().io, inventory, work.config, i, scopes[count]);
        if (error != ScopeError::none) {
            console::printf("iommu: scope rejected code=%u\n", uint64_t(error));
            return false;
        }
        targets[count++] = i;
    }
    if (count != 2 || scopes[0].vendor != scopes[1].vendor ||
        (scopes[0].segment == scopes[1].segment && scopes[0].requester == scopes[1].requester)) {
        return false;
    }
    console::printf("iommu: resolved sources=%x,%x unit=%x peer-unit=%x\n",
                    uint64_t(scopes[0].requester), uint64_t(scopes[1].requester),
                    scopes[0].registers, scopes[1].registers);
    if (!takeover.prepare(acpi::platform().io, pci::platform_discovery(), pci::platform_catalog(),
                          work.config) ||
        !takeover.count() || takeover.count() > 2) {
        return false;
    }
    // Complete every whole-unit handoff before enabling any engine. Firmware
    // unit order and aperture addresses do not determine device ownership.
    for (size_t u = 0; u < takeover.count(); ++u) {
        if (!takeover.quiesce(u, {&work, handoff_platform, handoff_function})) {
            console::printf("iommu: handoff failed scope=%u function=%u\n",
                            uint64_t(takeover.scope_error()), uint64_t(takeover.failed_at()));
            return false;
        }
    }
    engine_count = takeover.count();
    for (size_t u = 0; u < engine_count; ++u) {
        const auto& unit = *takeover.unit(u);
        if (!engines[u].initialize(takeover, u)) {
            return false;
        }
        console::printf("iommu: whole-unit handoff epoch=%u functions=%u requesters=%u units=%u\n",
                        takeover.epoch(), uint64_t(unit.members), uint64_t(unit.requesters),
                        uint64_t(engine_count));
        for (unsigned i = 0; i < 2; ++i) {
            if (unit.scope.registers == scopes[i].registers &&
                unit.scope.segment == scopes[i].segment && unit.scope.vendor == scopes[i].vendor &&
                takeover.covers(u, scopes[i].requester)) {
                if (units[i]) {
                    return false;
                }
                units[i] = &engines[u];
            }
        }
    }
    if (!units[0] || !units[1]) {
        return false;
    }
    auto& engine = *units[0];
    if (units[0] != units[1]) {
        Domain refused{};
        if (units[0]->attach(refused, scopes[1].requester) || refused.tables || refused.id ||
            units[1]->attach(refused, scopes[0].requester) || refused.tables || refused.id ||
            !units[0]->healthy() || !units[1]->healthy()) {
            return false;
        }
        console::write("iommu: cross-unit requester attachment refused before publication\n");
    }
    if (TUNIX_NIC_LAB) {
        const pci::Function* functions[2]{&inventory.functions[targets[0]],
                                          &inventory.functions[targets[1]]};
        for (unsigned i = 0; i < 2; ++i) {
            const auto* provider = device::reviewed_provider(*functions[i]);
            if (!provider) {
                return false;
            }
            devices[i] =
                memory::map_device({functions[i]->bars[0] & ~15ull}, provider->kernel_pages);
            if (!devices[i].base || !units[i]->attach(domains[i], scopes[i].requester) ||
                !units[i]->block(domains[i])) {
                return false;
            }
        }
        if (!initialize_laboratory_interrupts(engines, engine_count, takeover, units, scopes) ||
            !device::initialize_lab(units, domains, *work.ecam, functions, devices)) {
            return false;
        }
        console::write(
            "nic: reviewed fixture handoff with default-deny DMA and IRQ remapping ready\n");
        return true;
    }
    for (unsigned i = 0; i < 3; ++i) {
        backing[i] =
            memory::pages.allocate(1, 1, memory::pages.limit() > (1ull << 32) ? (1ull << 32) : 0);
        if (!backing[i]) {
            return false;
        }
        auto* p = static_cast<uint8_t*>(memory::physical_pointer({backing[i]}));
        for (unsigned b = 0; b < 4096; ++b) {
            p[b] = i ? 0xa5 : uint8_t(b ^ 0x5a);
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        const auto& f = inventory.functions[targets[i]];
        devices[i] = memory::map_device({f.bars[0] & ~15ull}, 1);
        domains[i].requester = scopes[i].requester;
        if (!devices[i].base) {
            return false;
        }
        // Default denial is exercised with a real bus master before attachment.
        if (!command(*work.ecam, f, true) || !transfer(i, 0x1000, true, 1) || !fault(i, 0x1000) ||
            !command(*work.ecam, f, false)) {
            return false;
        }
        if (!units[i]->attach(domains[i], scopes[i].requester)) {
            console::write("iommu: attach failed\n");
            return false;
        }
    }
    if (!engine.map(domains[0], 0x1000, backing[0], true, true) ||
        !engine.map(domains[0], 0x2000, backing[1], false, true) ||
        !units[1]->map(domains[1], 0x3000, backing[2], true, true)) {
        console::write("iommu: initial mappings failed\n");
        return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (!command(*work.ecam, inventory.functions[targets[i]], true)) {
            return false;
        }
    }
    console::write("iommu: attached/mapped; starting actual DMA\n");
    if (!transfer(0, 0x1000, false) || !transfer(0, 0x2000, true)) {
        return false;
    }
    auto* source = static_cast<uint8_t*>(memory::physical_pointer({backing[0]}));
    auto* destination = static_cast<uint8_t*>(memory::physical_pointer({backing[1]}));
    auto* foreign = static_cast<uint8_t*>(memory::physical_pointer({backing[2]}));
    for (unsigned b = 0; b < 4096; ++b) {
        if (source[b] != uint8_t(b ^ 0x5a) || destination[b] != (b < 256 ? source[b] : 0xa5) ||
            foreign[b] != 0xa5) {
            console::printf("iommu: data mismatch offset=%u source=%x dest=%x foreign=%x\n",
                            uint64_t(b), uint64_t(source[b]), uint64_t(destination[b]),
                            uint64_t(foreign[b]));
            fault(0, 0x1000);
            return false;
        }
    }
    Fault records[16];
    size_t faults;
    if (!engine.faults(records, 16, faults) || faults) {
        return false;
    }
    console::write("iommu: allowed bidirectional DMA and surrounding canaries verified\n");
    // Restrict the source mapping to read-only after the successful transfer. This
    // explicitly qualifies permission changes plus their completed invalidation.
    if (!engine.unmap(domains[0], 0x1000) ||
        !engine.map(domains[0], 0x1000, backing[0], true, false)) {
        return false;
    }
    for (unsigned b = 0; b < 4096; ++b) {
        source[b] = uint8_t(b ^ 0xc3);
    }
    const uint64_t rejected[] = {0x4000, 0x3000, 0x1000};
    for (uint64_t address : rejected) {
        if (!transfer(0, address, true, 1) || !fault(0, address)) {
            return false;
        }
    }
    if (!transfer(1, 0x2000, true, 1) || !fault(1, 0x2000) || !engine.unmap(domains[0], 0x2000) ||
        !transfer(0, 0x2000, true, 1) || !fault(0, 0x2000)) {
        return false;
    }
    for (unsigned b = 0; b < 4096; ++b) {
        if (source[b] != uint8_t(b ^ 0xc3) ||
            destination[b] != (b < 256 ? uint8_t(b ^ 0x5a) : 0xa5) || foreign[b] != 0xa5) {
            return false;
        }
    }
    {
        Engine::Completion first, later;
        Engine inactive;
        auto& foreign = units[0] == units[1] ? inactive : *units[1];
        if (!engine.block(domains[0], &first) || !units[1]->block(domains[1], &later) ||
            foreign.wait(first) || !units[1]->wait(later) || !engine.wait(first) ||
            engine.wait(first) || !engine.healthy()) {
            return false;
        }
        if (units[0] != units[1]) {
            console::write("iommu: wrong live engine rejected completion; owner completed\n");
        }
        console::write("iommu: ordered completion tokens and engine binding verified\n");
    }
    for (unsigned i = 0; i < 2; ++i) {
        // Quiescent EDU has completed its last request. Keep BME set briefly
        // after blocking to prove the withdrawn context denies actual DMA.
        if (!transfer(i, 0x1000, true, 1) || !fault(i, 0x1000) ||
            !command(*work.ecam, inventory.functions[targets[i]], false)) {
            return false;
        }
    }
    if (backing[0] >= (1ull << 32) && backing[1] >= (1ull << 32) && backing[2] >= (1ull << 32)) {
        console::write("iommu: DMA backing above 4 GiB verified\n");
    }
    // Published engine/domain structures remain boot-owned, including in every
    // failure path. General release/reuse belongs to the retirement stage.
    console::write(
        "iommu: DMA permissions/unmapped/foreign/retired faults verified; canaries intact\n");
    if (TUNIX_IOMMU_INTERRUPT_LAB) {
        const pci::Function* functions[] = {&inventory.functions[targets[0]],
                                            &inventory.functions[targets[1]]};
        if (!test_interrupts(engines, engine_count, takeover, units, scopes, *work.ecam, functions,
                             devices) ||
            (TUNIX_IOMMU_USER_LAB &&
             !device::initialize_lab(units, domains, *work.ecam, functions, devices))) {
            return false;
        }
    }
    return true;
}

void worker(void* context) {
    auto& work = *static_cast<Work*>(context);
    work.success = run(work);
}
}

bool laboratory_dma_active() {
    if (!engine_count) {
        return false;
    }
    for (size_t i = 0; i < engine_count; ++i) {
        if (!engines[i].healthy()) {
            return false;
        }
    }
    return true;
}

bool laboratory_interrupts_active() {
    if (!engine_count) {
        return false;
    }
    for (size_t i = 0; i < engine_count; ++i) {
        if (!engines[i].interrupt_remapping_active()) {
            return false;
        }
    }
    return true;
}

bool test_q35(pci::Config config, const pci::Inventory& inventory, const acpi::Ecam& ecam) {
    Work work{config, &inventory, &ecam, false};
    auto* task = thread::create(worker, &work, x86::current_cpu().id);
    if (!task) {
        return false;
    }
    {
        x86::IrqGuard restore_interrupts;
        x86::enable_interrupts();
        while (!thread::finished(*task)) {
            if (!thread::run_one()) {
                x86::pause();
            }
        }
    }
    return thread::reap(*task) && work.success;
}
}
