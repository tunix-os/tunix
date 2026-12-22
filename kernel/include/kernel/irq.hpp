// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
    bool prepared = false, changing = false, directed_eoi = false;
    uint8_t eoi_vector = 0;
};

bool initialize();

// Boot transition only, all I/O APICs quiescent, no active routes or global NMI sources.
// Preparation runs before the short masked register commit. A sleepable backend
// requires a BSP-pinned ordinary thread with IF set and no atomic exclusions.
struct PreparedRoute {
    uint64_t entry = 0;
    bool directed_eoi = false;
    uint8_t eoi_vector = 0;
};

using Remap = bool (*)(void*, size_t controller, unsigned pin, uint32_t, uint8_t, bool,
                       PreparedRoute&);
bool remapping_quiescent();
bool valid_gsi(acpi::Gsi);
unsigned controller_pins(size_t controller);
bool install_remapper(Remap, void*, bool directed_eoi);
void finish_eoi(uint8_t vector); // IRQ core, after LAPIC EOI; never sleeps.

struct Message {
    Handler handler = nullptr;
    void* context = nullptr;
    uint8_t vector = 0;
    x86::CpuId cpu{0}; ///< Vector table owner; hardware destination must match.
};

// Stable boot-owned storage; source must be masked before retirement. BSP only.
// Remote targets require sleepable BSP-pinned thread context, with no atomic
// exclusion. A bounded synchronous RPC installs/removes the CPU-local handler.
// Retired vectors remain reserved on their original CPU and cannot migrate.
bool create_message(Message&, Handler, void*, x86::CpuId target = {0});
bool retire_message(Message&);

// Control plane, BSP process/boot context, no locks or preemption exclusions.
// Immutable remappers preserve IF and exclude local scheduling. Mutable
// create/migrate/retire require IF set and serialize with a control mutex; only
// the final IOAPIC register commit masks interrupts. Failures leave routes masked.
// Mask/unmask remain bounded, nonblocking operations that preserve incoming IF.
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
