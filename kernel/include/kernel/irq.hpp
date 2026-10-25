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
// Boot transition only, one IOAPIC, no active routes or global NMI sources.
// Formatter is immutable/nonblocking; the trusted IOAPIC bank needs no invalidation.
using Remap = bool (*)(void*, uint32_t, uint8_t, bool, uint64_t&);
bool remapping_quiescent();
bool install_remapper(Remap, void*);

struct Message {
    Handler handler = nullptr;
    void* context = nullptr;
    uint8_t vector = 0;
};

// Stable boot-owned storage; source must be masked before retirement. BSP only.
bool create_message(Message&, Handler, void*);
bool retire_message(Message&);

// Control plane, BSP process/boot context, no locks or preemption exclusions.
// Calls preserve IF and exclude local scheduling across the whole transaction.
// Owners must establish source quiescence before device teardown. A boot-owned
// level source may instead suspend delivery while retaining all hardware state
// and callback context; that is not evidence of device/DMA quiescence.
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
