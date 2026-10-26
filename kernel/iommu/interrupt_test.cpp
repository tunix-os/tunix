#include <kernel/acpi_runtime.hpp>
#include <kernel/iommu_interrupt_test.hpp>
#include <kernel/irq.hpp>
#include <kernel/device_event.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/console.hpp>
#include <kernel/irq_state.hpp>

namespace kernel::iommu {
namespace {
struct Source {
    irq::Message message;
    memory::DeviceMapping config;
    volatile uint16_t* control;
    volatile uint32_t* address;
    volatile uint16_t* data;
    volatile uint32_t* registers;
    device::Event event;
    uint64_t deliveries = 0;
};

Source sources[2]; // Stable after masking/retirement, including failed setup.

void notify(void* context) {
    auto& source = *static_cast<Source*>(context);
    *source.control &= ~1u; // Disable MSI; PCI INTx is independently disabled.
    (void)*source.control;
    __atomic_add_fetch(&source.deliveries, uint64_t(1), __ATOMIC_RELAXED);
    source.event.publish();
}

bool wait(Source& source, uint64_t count) {
    const auto deadline = clock::now() + 1000000000;
    while (clock::now() < deadline) {
        {
            x86::IrqGuard guard;
            if (__atomic_load_n(&source.deliveries, __ATOMIC_RELAXED) == count) {
                return true;
            }
        }
        thread::sleep_until(clock::now() + 1000000);
    }
    return false;
}

bool arm(Source& source, bool acknowledge) {
    x86::IrqGuard guard;
    if (!source.event.acknowledge(source.event.sequence)) {
        return false;
    }
    if (acknowledge) {
        source.registers[0x64 / 4] = ~0u;
    }
    *source.control |= 1;
    (void)*source.control;
    // Sticky status closes the disabled-to-enabled notification window.
    if (source.registers[0x24 / 4]) {
        notify(&source);
    }
    return true;
}

bool rejected(Engine& engine, uint16_t requester, unsigned reason) {
    Fault faults[16];
    size_t count;
    if (!engine.faults(faults, 16, count) || !count) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (faults[i].requester != requester || faults[i].reason != reason) {
            console::printf("iommu: interrupt fault source=%x reason=%x expected=%x\n",
                            uint64_t(faults[i].requester), uint64_t(faults[i].reason),
                            uint64_t(reason));
            return false;
        }
    }
    return true;
}
}

bool initialize_laboratory_interrupts(Engine* engines, size_t count, const TakeoverPlan& plan,
                                      Engine* const units[2], const Scope* scopes) {
    const auto& platform = acpi::platform();
    Engine* ioapic = nullptr;
    uint16_t source = 0;
    if (platform.io_apic_count != 1 || count != plan.count()) {
        return false;
    }
    for (size_t u = 0; u < count; ++u) {
        uint16_t candidate;
        const auto result =
            resolve_ioapic(platform.io, plan.unit(u)->scope, platform.io_apics[0].id, candidate);
        if (result == ScopeError::none) {
            if (ioapic) {
                return false;
            }
            ioapic = &engines[u];
            source = candidate;
        } else if (result != ScopeError::absent) {
            return false;
        }
    }
    if (!ioapic || !irq::finish_self_tests() || !acpi::pause_runtime_delivery() ||
        !irq::remapping_quiescent()) {
        return false;
    }
    for (size_t u = 0; u < count; ++u) {
        if (!engines[u].enable_interrupts(&engines[u] == ioapic ? &source : nullptr)) {
            return false;
        }
    }
    if (!irq::install_remapper(
            [](void* p, unsigned pin, uint32_t dest, uint8_t vector, bool level,
               irq::PreparedRoute& entry) {
                return static_cast<Engine*>(p)->prepare_ioapic(pin, dest, vector, level, entry);
            },
            ioapic, ioapic->vendor() == Vendor::amd)) {
        console::write("iommu: interrupt transition failed\n");
        return false;
    }
    if (units[0] != units[1]) {
        uint64_t entry = 0;
        auto* pci_only = units[0] == ioapic ? units[1] : units[0];
        if (pci_only->ioapic_entry(x86::current_cpu().apic_id.value, 0x40, false, entry) ||
            units[0]->interrupt(7, scopes[1].requester, x86::current_cpu().apic_id.value, 0x40) ||
            units[1]->interrupt(7, scopes[0].requester, x86::current_cpu().apic_id.value, 0x40) ||
            !units[0]->healthy() || !units[1]->healthy()) {
            return false;
        }
        console::write("iommu: cross-unit MSI and non-owner IOAPIC routes refused\n");
    }
    if (!acpi::resume_runtime_delivery()) {
        return false;
    }
    console::write(
        ioapic->vendor() == Vendor::intel
            ? "iommu: interrupt remapping active; CFIS=0 compatibility blocking requested\n"
            : "iommu: AMD interrupt remapping active; default-deny per-source tables\n");
    return true;
}

bool test_interrupts(Engine* engines, size_t count, const TakeoverPlan& plan,
                     Engine* const units[2], const Scope* scopes, const acpi::Ecam& ecam,
                     const pci::Function* const functions[2], memory::DeviceMapping* devices) {
    if (!initialize_laboratory_interrupts(engines, count, plan, units, scopes)) {
        return false;
    }
    auto& engine = *units[0];
    const auto& scope = scopes[0];
    for (unsigned i = 0; i < 2; ++i) {
        auto& s = sources[i];
        const auto& f = *functions[i];
        uint64_t physical;
        const auto cap = f.capabilities[pci::msi];
        if (!cap || cap > 0xf0 || !pci::ecam_address(ecam, f.address, 0, 4, physical)) {
            return false;
        }
        s.config = memory::map_device({physical}, 1);
        if (!s.config.base) {
            return false;
        }
        auto* bytes = static_cast<uint8_t*>(s.config.base);
        auto* command = reinterpret_cast<volatile uint16_t*>(bytes + 4);
        *command =
            *command | (1 << 10) | 4u; // MSI requires bus mastering; DMA context stays blocked.
        s.control = reinterpret_cast<volatile uint16_t*>(bytes + cap + 2);
        if (!(*s.control & 128) || (*s.control & 1)) {
            return false;
        }
        s.address = reinterpret_cast<volatile uint32_t*>(bytes + cap + 4);
        s.registers = static_cast<volatile uint32_t*>(devices[i].base);
        if (!irq::create_message(s.message, notify, &s) ||
            !units[i]->interrupt(i, scopes[i].requester, x86::current_cpu().apic_id.value,
                                 s.message.vector)) {
            return false;
        }
        s.address[0] = units[i]->message_address(i);
        s.address[1] = 0;
        s.data = reinterpret_cast<volatile uint16_t*>(bytes + cap + 12);
        *s.data = units[i]->message_data(i);
        *s.control = (*s.control & ~0x71u) | 1;
        s.registers[0x60 / 4] = 1;
        if (!wait(s, 1) || !s.event.readable()) {
            console::write("iommu: remapped MSI delivery failed\n");
            return false;
        }
    }
    auto& a = sources[0];
    auto& b = sources[1];
    for (unsigned i = 0; i < 1024; ++i) {
        a.registers[0x60 / 4] = 1;
    }
    thread::sleep_until(clock::now() + 10000000);
    if (__atomic_load_n(&a.deliveries, __ATOMIC_RELAXED) != 1 || !arm(a, false) ||
        __atomic_load_n(&a.deliveries, __ATOMIC_RELAXED) != 2 || a.event.sequence != 2 ||
        !arm(a, true)) {
        return false;
    }
    // Wrong table index cannot redirect A's message to B's handler.
    // A shared engine rejects the foreign SID; separate tables reject the absent entry.
    a.address[0] = engine.message_address(1);
    *a.data = engine.message_data(1);
    a.registers[0x60 / 4] = 1;
    if (!rejected(engine, scope.requester,
                  engine.vendor() == Vendor::amd ? 2 : (units[0] == units[1] ? 0x26 : 0x22)) ||
        __atomic_load_n(&b.deliveries, __ATOMIC_RELAXED) != 1 ||
        __atomic_load_n(&a.deliveries, __ATOMIC_RELAXED) != 2) {
        return false;
    }
    a.registers[0x64 / 4] = ~0u;
    {
        if (!irq::external_self_test() || !irq::migration_self_test({1}) ||
            !irq::finish_self_tests()) {
            console::write("iommu: remapped IOAPIC test failed\n");
            return false;
        }
    }
    console::write(
        "iommu: MSI requester rejection/coalescing and remapped IOAPIC migration passed\n");
    a.address[0] = 0xfee00000u | (x86::current_cpu().apic_id.value << 12);
    // A controlled compatibility message targets only our own harmless handler.
    // A delivered message is a bypass even if the implementation reports CFIS=0.
    *a.data = a.message.vector;
    a.registers[0x60 / 4] = 1;
    thread::sleep_until(clock::now() + 10000000);
    if (__atomic_load_n(&a.deliveries, __ATOMIC_RELAXED) != 2) {
        for (auto& s : sources) {
            *s.control &= ~1u;
            auto* command =
                reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(s.config.base) + 4);
            *command &= ~4u;
            (void)*command;
        }
        console::printf(
            "iommu: UNSAFE compatibility MSI bypass delivered=%u expected=2; bus masters disabled\n",
            __atomic_load_n(&a.deliveries, __ATOMIC_RELAXED));
        return false;
    }
    if (!rejected(engine, scope.requester, engine.vendor() == Vendor::amd ? 2 : 0x25) ||
        __atomic_load_n(&a.deliveries, __ATOMIC_RELAXED) != 2) {
        return false;
    }
    a.registers[0x64 / 4] = ~0u;
    *a.data = engine.message_data(0);
    a.address[0] = engine.message_address(0);
    a.registers[0x60 / 4] = 1;
    if (!wait(a, 3)) {
        return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        auto& s = sources[i];
        *s.control &= ~1u;
        (void)*s.control;
        s.registers[0x64 / 4] = ~0u;
        if (!units[i]->remove_interrupt(i) || !irq::retire_message(s.message)) {
            return false;
        }
        auto* command =
            reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(s.config.base) + 4);
        *command &= ~4u;
        s.event.revoke();
    }
    console::write(
        "iommu: MSI source validation, compatibility rejection, coalescing and IOAPIC migration verified\n");
    if (TUNIX_IOMMU_FAULT_OVERFLOW) {
        if (units[0] != units[1]) {
            return false;
        }
        // Distinct requesters prevent same-source fault compression. Both IRTEs
        // are absent, and no record is consumed until the second request arrives.
        for (auto& s : sources) {
            auto* command =
                reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(s.config.base) + 4);
            *command |= 4u;
            *s.control |= 1;
            s.registers[0x60 / 4] = 1;
        }
        if (engine.vendor() == Vendor::amd) {
            // AMD's event ring holds 255 records; overflow needs real rejected
            // requests beyond that capacity, rather than Intel's two-record case.
            for (unsigned i = 0; i < 256; ++i) {
                sources[i & 1].registers[0x60 / 4] = 1;
            }
        }
        for (auto& s : sources) {
            *s.control &= ~1u;
            (void)*s.control;
            auto* command =
                reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(s.config.base) + 4);
            *command &= ~4u;
            if (*command & 4u) {
                return false;
            }
        }
        Fault records[16];
        size_t count;
        if (engine.faults(records, 16, count) || engine.healthy() || count) {
            return false;
        }
        console::write(
            "iommu: fault overflow contained; all EDU bus masters disabled; backing retained\n");
        return false; // Intentional fail-stop profile; never start userspace.
    }
    return true;
}
}
