// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/power.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/acpi_runtime.hpp>
#include <kernel/debug.hpp>
#include <kernel/thread.hpp>
#include <kernel/wait.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/device_ownership.hpp>
#include <tunix/power.h>
#include <tunix/abi.h>
#if TUNIX_ACPI_NAMESPACE && TUNIX_ACPI_HARDWARE
#include <uacpi/sleep.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>
#include <uacpi/acpi.h>
#include <uacpi/namespace.h>
#include <uacpi/kernel_api.h>
#endif

namespace kernel::power {
namespace {
// Mount lifetimes and transitions share one sleepable control-plane lock. A
// successful freeze keeps it until power-off, preventing a late writable mount.
constinit thread::Mutex mutex;
bool button_pending = false;
constexpr unsigned claimed = 1u << 8;
unsigned pending_request = 0;
OwnedArray<Storage*> storage;
OwnedArray<Controller*> controllers;

#if TUNIX_ACPI_NAMESPACE && TUNIX_ACPI_HARDWARE
struct Reset {
    bool cf9 = false;
    uint8_t value = 0;
};

bool describe_reset(Reset& reset) {
    uacpi_table table{};
    if (uacpi_table_find_by_signature("FACP", &table) != UACPI_STATUS_OK)
        return false;
    const auto* fadt = static_cast<const acpi_fadt*>(table.ptr);
    const bool supported =
        table.hdr->length >= offsetof(acpi_fadt, reset_value) + 1 &&
        (fadt->flags & ACPI_RESET_REG_SUP) && fadt->reset_reg.address &&
        (fadt->reset_reg.address_space_id == 0 || fadt->reset_reg.address_space_id == 1 ||
         fadt->reset_reg.address_space_id == 2);
    if (supported && fadt->reset_reg.address_space_id == 1 && fadt->reset_reg.address == 0xcf9 &&
        fadt->reset_reg.register_bit_width == 8 && !fadt->reset_reg.register_bit_offset)
        reset = {true, fadt->reset_value};
    uacpi_table_unref(&table);
    return supported;
}
#endif

// Owners keep entries stable through removal. Reuse vacant positions so mount
// churn does not grow the vector beyond peak simultaneous participation.
template <class T> bool enroll(OwnedArray<T*>& participants, T& entry) {
    size_t vacant = participants.size;
    for (size_t i = 0; i < participants.size; ++i) {
        const auto* existing = participants[i];
        if (existing && existing->context == entry.context)
            return false;
        if (!existing && vacant == participants.size)
            vacant = i;
    }
    if (!participants.ensure(vacant + 1))
        return false;
    participants[vacant] = &entry;
    return true;
}
}

void button_pressed() {
    __atomic_store_n(&button_pending, true, __ATOMIC_RELEASE);
}

bool take_button() {
    return __atomic_exchange_n(&button_pending, false, __ATOMIC_ACQ_REL);
}

long request(unsigned operation) {
    if (operation != TU_POWER_REBOOT && operation != TU_POWER_OFF)
        return -TU_EINVAL;
#if TUNIX_ACPI_NAMESPACE && TUNIX_ACPI_HARDWARE
    if (!TUNIX_ACPI_RUNTIME || !acpi::runtime_ready())
        return -TU_ENOTSUP;
    if (!acpi::begin_evaluation())
        return -TU_EBUSY;
    Reset reset;
    uacpi_namespace_node* s5 = nullptr;
    const bool supported =
        operation == TU_POWER_REBOOT
            ? describe_reset(reset)
            : uacpi_namespace_node_find(nullptr, "\\_S5", &s5) == UACPI_STATUS_OK;
    acpi::end_evaluation();
    if (!supported)
        return -TU_ENOTSUP;
    unsigned idle = 0;
    return __atomic_compare_exchange_n(&pending_request, &idle, operation, false, __ATOMIC_RELEASE,
                                       __ATOMIC_RELAXED)
               ? 0
               : -TU_EBUSY;
#else
    return -TU_ENOTSUP;
#endif
}

long take_request() {
    unsigned next = __atomic_load_n(&pending_request, __ATOMIC_ACQUIRE);
    if (!next || (next & claimed))
        return 0;
    return __atomic_compare_exchange_n(&pending_request, &next, next | claimed, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
               ? next
               : 0;
}

unsigned active_request() {
    const auto request = __atomic_load_n(&pending_request, __ATOMIC_ACQUIRE);
    return (request & claimed) ? request & ~claimed : 0;
}

bool add_controller(Controller& entry) {
    if (!entry.context || !entry.shutdown || !mutex.lock())
        return false;
    const bool ok = enroll(controllers, entry);
    mutex.unlock();
    return ok;
}

bool add(Storage& entry) {
    if (!entry.context || !entry.prepare || !entry.release || !entry.commit || !mutex.lock())
        return false;
    const bool ok = enroll(storage, entry);
    mutex.unlock();
    return ok;
}

void remove(Storage& entry, void (*retire)(void*)) {
    if (!entry.context)
        return;
    if (!mutex.lock())
        debug::panic("power", "invalid storage retirement context");
    if (retire)
        retire(entry.context);
    for (auto& slot : storage)
        if (slot == &entry)
            slot = nullptr;
    mutex.unlock();
}

long finish(unsigned operation) {
    if (operation != TU_POWER_REBOOT && operation != TU_POWER_OFF)
        return -TU_EINVAL;
#if TUNIX_ACPI_NAMESPACE && TUNIX_ACPI_HARDWARE
    if (!TUNIX_ACPI_RUNTIME || !acpi::runtime_ready())
        return -TU_ENOTSUP;
    if (!mutex.try_lock())
        return -TU_EBUSY;

    struct Unlock {
        ~Unlock() {
            mutex.unlock();
        }
    } unlock;

    if (!acpi::begin_evaluation())
        return -TU_EBUSY;

    struct Evaluation {
        ~Evaluation() {
            acpi::end_evaluation();
        }
    } evaluation;

    Reset reset;
    // Refuse an absent FADT reset interface before freezing or closing disks.
    if (operation == TU_POWER_REBOOT) {
        if (!describe_reset(reset))
            return -TU_ENOTSUP;
        if (reset.cf9 && !device::reserve_ownership({device::SpaceKind::io, 0}, {0xcf9, 0xcfa}, 0))
            return -TU_EBUSY;
    }

    size_t prepared = 0;

    struct Thaw {
        size_t& prepared;

        ~Thaw() {
            while (prepared) {
                auto* entry = storage[--prepared];
                if (entry)
                    entry->release(entry->context);
            }
        }
    } thaw{prepared};

    for (; prepared < storage.size; ++prepared)
        if (auto* entry = storage[prepared])
            if (auto error = entry->prepare(entry->context))
                return error;

    if (operation == TU_POWER_OFF) {
        thread::BspControlScope control;
        const auto status = uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5);
        if (status != UACPI_STATUS_OK) {
            KLOG(error, "power", "S5 preparation failed: %s", uacpi_status_to_string(status));
            return status == UACPI_STATUS_NOT_FOUND ? -TU_ENOTSUP : -TU_EIO;
        }
    }

    // Mark filesystems clean only once firmware preparation has succeeded. No
    // userspace write can race these close records: all I/O leases stay held.
    // From here onward failures retain storage and stop, never thaw closed disks.
    for (auto* entry : storage)
        if (entry)
            if (entry->commit(entry->context))
                debug::panic("power", "filesystem close failed; frozen storage retained");
    for (auto* controller : controllers)
        if (controller && !controller->shutdown(controller->context))
            debug::panic("power", "controller shutdown failed; frozen storage retained");
    KLOG(info, "power", "filesystems frozen and clean; ACPI %s",
         operation == TU_POWER_REBOOT ? "reboot" : "S5 shutdown");
    thread::BspControlScope control;
    if (reset.cf9) {
        // CF9 aliases the protected PCI-config port range. Generic AML remains
        // denied there. Only this committed transition may issue the exact
        // byte and value from the checked FADT; this is never a guessed fallback.
        x86::out8(0xcf9, reset.value);
        for (unsigned i = 0; i < 10000; ++i)
            uacpi_kernel_stall(100);
        debug::panic("power", "FADT reset timed out; frozen storage retained");
    }
    const auto status = operation == TU_POWER_REBOOT
                            ? uacpi_reboot()
                            : uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S5);
    KLOG(error, "power", "firmware transition returned: %s", uacpi_status_to_string(status));
    debug::panic("power", "ACPI transition failed; frozen storage retained");

#else
    return -TU_ENOTSUP;
#endif
}
}
