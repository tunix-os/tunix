// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi_runtime.hpp>
#if TUNIX_ACPI_NAMESPACE
#include <kernel/irq.hpp>
#include <kernel/stable_index.hpp>
#include <kernel/apic.hpp>
#include <kernel/acpi_event_budget.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/smp.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <kernel/power.hpp>
#include <kernel/x86_io.hpp>
#include <uacpi/kernel_api.h>
#include <uacpi/event.h>
#include <uacpi/acpi.h>
#include <uacpi/notify.h>
#include <uacpi/namespace.h>
#include <uacpi/utilities.h>

namespace {
using namespace kernel;

struct Interrupt {
    irq::Route* route = nullptr;
    uacpi_interrupt_handler handler = nullptr;
    void* context = nullptr;
    bool retired = false;
    acpi::EventBudget budget;
};

// Firmware control is serialized on the BSP. Callback addresses must remain
// stable through retirement and remapper transitions.
StableIndex<Interrupt> sources;
size_t source_count;

void deliver(void* pointer) {
    auto& source = *static_cast<Interrupt*>(pointer);
    constexpr uint64_t interval = TUNIX_ACPI_STORM_TEST ? 60000000000ull : 100000000;
    constexpr uint64_t limit = TUNIX_ACPI_STORM_TEST ? 4 : 4096;
    if (!source.budget.accept(clock::reference_now(), interval, limit)) {
        if (!irq::mask_from_interrupt(*source.route)) {
            debug::panic("acpi", "SCI storm masking failed");
        }
        // Retain backing and firmware state. Fatal NMI stops other CPUs even
        // when ordinary interrupts are masked; no hardware-quiescence claim.
        // Emergency raw output precedes peer NMIs, so their fatal records do
        // not interleave with our containment evidence. No formatter/lock here.
        console::write(
            "[panic] acpi: SCI storm contained; delivery masked and firmware state retained\n");
        (void)apic::send({0}, (3u << 18) | (4u << 8));
        for (;;) {
            asm volatile("cli; hlt" ::: "memory");
        }
    }
    source.handler(source.context); // uACPI clears the source; IRQ core owns EOI.
}

bool retire(Interrupt& source) {
    x86::IrqGuard restore;
    x86::enable_interrupts();
    const auto begin = clock::reference_now();
    do {
        if (irq::retire(*source.route)) {
            return true;
        }
        thread::yield(); // Let a previously accepted vector complete and EOI.
    } while (clock::reference_now() - begin < 100000000);
    return false;
}
}

namespace kernel::acpi {
bool resume_runtime_delivery() {
    if (!TUNIX_ACPI_HARDWARE || !runtime_ready()) {
        return true;
    }
    if (x86::current_cpu().id.value) {
        return false;
    }
    for (size_t i = 0; i < source_count; ++i) {
        auto& source = *sources.find(i);
        if (!source.route) {
            continue;
        }
        if (source.retired) {
            auto* old = source.route;
            source.route = irq::create(old->gsi, old->level, old->low, deliver, &source);
            if (!source.route) {
                debug::panic("acpi", "SCI resume lost retained route");
            }
            source.retired = false;
        }
        if (!irq::unmask(*source.route)) {
            debug::panic("acpi", "SCI resume failed");
        }
    }
    open_evaluation_admission();
    return true;
}

bool pause_runtime_delivery() {
    if (!TUNIX_ACPI_HARDWARE || !runtime_ready()) {
        return true;
    }
    if (x86::current_cpu().id.value || !close_evaluation_admission()) {
        return false;
    }
    x86::IrqGuard restore;
    x86::enable_interrupts();
    const auto begin = clock::reference_now();
    do {
        // Leave SCI live while callbacks drain: AML may need the global-lock
        // release interrupt. Never wait for a callback with its source masked.
        if (runtime_work_pending()) {
            thread::yield();
            continue;
        }
        bool ok = true;
        for (size_t i = 0; i < source_count; ++i) {
            auto& source = *sources.find(i);
            if (source.route && !source.retired) {
                source.retired = retire(source);
                ok &= source.retired;
            }
        }
        if (ok && !runtime_work_pending()) {
            KLOG(info, "acpi", "SCI delivery and callbacks paused for remapper transition");
            return true;
        }
        // An accepted vector may have submitted work while retiring. Restore
        // delivery before permitting that work to run or retrying the drain.
        resume_runtime_delivery();
        if (!close_evaluation_admission()) {
            return false;
        }
    } while (clock::reference_now() - begin < 100000000);
    resume_runtime_delivery();
    return false;
}

bool initialize_runtime_events() {
#if TUNIX_ACPI_HARDWARE
    const auto notify = [](void*, uacpi_namespace_node* node, uacpi_u64 value) -> uacpi_status {
        // Notify callbacks run in sleepable firmware work context. Match the
        // standard power-button identity; unrelated 0x80 notifications are not
        // permission to reset the machine. The callback never performs reset.
        const char* power_ids[]{"PNP0C0C", nullptr};
        if (value == 0x80 && uacpi_device_matches_pnp_id(node, power_ids)) {
            power::button_pressed();
            KLOG(info, "acpi", "control-method power-button request queued for init");
        }
        const char* path = uacpi_namespace_node_generate_absolute_path(node);
        KLOG(info, "acpi", "Notify %s value=%x; no device ownership change",
             path ? path : "<unavailable>", value);
        uacpi_free_absolute_path(path);
        return UACPI_STATUS_OK;
    };
    if (uacpi_install_notify_handler(uacpi_namespace_root(), notify, nullptr) != UACPI_STATUS_OK) {
        return false;
    }
    uacpi_bool reduced;
    if (uacpi_is_platform_reduced_hardware(&reduced) != UACPI_STATUS_OK) {
        return false;
    }
    if (!reduced && !(platform().fadt_flags & ACPI_PWR_BUTTON)) {
        auto handler = [](void*) -> uacpi_interrupt_ret {
            // Upstream clears fixed status before invoking us. Reporting is
            // allocation-free. The kernel log worker mirrors it to the console.
            power::button_pressed();
            debug::log_from_interrupt(debug::Level::info, "acpi",
                                      "fixed power-button event queued for init");
            return UACPI_INTERRUPT_HANDLED;
        };
        if (uacpi_install_fixed_event_handler(UACPI_FIXED_EVENT_POWER_BUTTON, handler, nullptr) !=
            UACPI_STATUS_OK) {
            return false;
        }
    }
#endif
    return true;
}

bool finalize_runtime_events() {
#if TUNIX_ACPI_HARDWARE
    // No suspend/wake policy is advertised. Enable runtime AML GPE handlers
    // after namespace/resource initialization; retain all device ownership.
    if (uacpi_finalize_gpe_initialization() != UACPI_STATUS_OK) {
        return false;
    }
    KLOG(info, "acpi", "runtime GPE handlers enabled; wake/hotplug ownership retained");
#endif
    return true;
}

bool synchronize_runtime_interrupts() {
    // All ACPI routes are BSP-affine. The non-nesting IRQ entry guarantees that
    // this RPC runs after an in-flight handler, before the caller drains work.
    return !TUNIX_ACPI_HARDWARE || smp::call(x86::CpuId{0}, [](void*) {}, nullptr);
}
}

extern "C" {
uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 interrupt,
                                                    uacpi_interrupt_handler handler,
                                                    uacpi_handle context, uacpi_handle* out) {
    if (!TUNIX_ACPI_HARDWARE || !handler || !out || x86::current_cpu().id.value) {
        acpi::reject_hardware_access();
        return UACPI_STATUS_DENIED;
    }
    acpi::Gsi gsi{interrupt};
    bool low = true, level = true; // SCI defaults; explicit MADT overrides win.
    if (const auto* route = acpi::platform().interrupt_override(interrupt)) {
        gsi = route->gsi;
        const auto polarity = route->flags & 3, trigger = (route->flags >> 2) & 3;
        low = polarity == 0 || polarity == 3;
        level = trigger == 0 || trigger == 3;
    }
    size_t slot = 0;
    while (slot < source_count && sources.find(slot)->route)
        ++slot;
    auto* record = sources.prepare(slot);
    if (!record)
        return UACPI_STATUS_OUT_OF_MEMORY;
    if (slot == source_count)
        ++source_count;
    auto& source = *record;
    source.handler = handler;
    source.context = context;
    source.route = irq::create(gsi, level, low, deliver, &source);
    if (!source.route) {
        source = {};
        return UACPI_STATUS_OUT_OF_MEMORY;
    }
    if (!irq::unmask(*source.route)) {
        if (!retire(source)) {
            debug::panic("acpi", "interrupt installation rollback could not drain");
        }
        source = {};
        return UACPI_STATUS_INTERNAL_ERROR;
    }
    *out = &source;
    KLOG(info, "acpi", "interrupt GSI=%u polarity=%s trigger=%s BSP route ready",
         uint64_t(gsi.value), low ? "low" : "high", level ? "level" : "edge");
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler handler,
                                                      uacpi_handle handle) {
    if (x86::current_cpu().id.value) {
        debug::panic("acpi", "interrupt removal outside BSP control plane");
    }
    for (size_t i = 0; i < source_count; ++i) {
        auto& source = *sources.find(i);
        if (&source != handle || !source.route || source.handler != handler) {
            continue;
        }
        if (!retire(source)) {
            // uACPI ignores the callback's status during reset. Never let it
            // release handler contexts when delivery retirement is uncertain.
            debug::panic("acpi", "interrupt removal could not establish callback retirement");
        }
        source = {};
        return UACPI_STATUS_OK;
    }
    debug::panic("acpi", "unmatched interrupt removal");
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request* request) {
    if (request && request->type == UACPI_FIRMWARE_REQUEST_TYPE_BREAKPOINT) {
        KLOG(warning, "acpi", "firmware AML breakpoint");
        return UACPI_STATUS_OK;
    }
    debug::panic("acpi", "firmware AML fatal request");
}
}
#else
namespace kernel::acpi {
bool pause_runtime_delivery() {
    return true;
}

bool resume_runtime_delivery() {
    return true;
}
}
#endif
