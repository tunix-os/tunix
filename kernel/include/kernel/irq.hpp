#pragma once
#include <kernel/acpi.hpp>
#include <kernel/cpu.hpp>

namespace kernel::irq {
using Handler = void (*)(void*);

// Routes have stable storage and retain per-CPU vector reservations after
// migration. Retirement removes callback ownership, not those reservations.
struct Route {
    acpi::Gsi gsi{};
    x86::CpuId cpu{};
    uint8_t vector = 0;
    bool level = false, low = false, enabled = false;
    Handler handler = nullptr;
    void* context = nullptr;
    uint64_t deliveries = 0;
    uint8_t vectors[x86::max_cpus]{}; // Reserved for this source, even across migration.
};

bool initialize();
// Control plane, BSP process/boot context, no locks or preemption exclusions.
// Calls preserve IF and exclude local scheduling across the whole transaction.
// Source must be stopped before mask/migrate/retire.
// IRQ core owns EOI. Handler must clear level sources before returning.
Route* create(acpi::Gsi gsi, bool level, bool low, Handler handler, void* context);
bool mask(Route& route);
bool mask_from_interrupt(Route& route); // Stable route, owner IRQ context, IF clear.
bool unmask(Route& route);
bool migrate(Route& route, x86::CpuId target);
bool retire(Route& route);
bool external_self_test();
bool migration_self_test(x86::CpuId target);
bool finish_self_tests(); // Stop/retire the disposable test source before user ownership.
}
