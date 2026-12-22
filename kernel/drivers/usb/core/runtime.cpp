// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/runtime.hpp>
#include <kernel/device_tree.hpp>
#include <kernel/interactive_profile.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/tuning.hpp>
#include <new>
#include <tunix/abi.h>

namespace kernel::usb::runtime {
namespace {
constinit SpinLock lock;
constinit thread::WaitQueue changed;
constinit Registry registry;
constinit Outputs outputs;
uint64_t generation = 0;
constinit sched::WakeSource physical_reports;
}

sched::WakeSource& wake_source() {
    return physical_reports;
}

uint64_t sequence() {
    return __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
}

void notify_change() {
    __atomic_add_fetch(&generation, 1, __ATOMIC_RELEASE);
    changed.wake_all();
}

void release_event(Event& event) {
    if (auto* payload = event.payload) {
        event.payload = nullptr;
        memory::deallocate(payload);
    }
}

void release_events(RetiredEvents retired) {
    while (auto* payload = retired.payloads) {
        retired.payloads = payload->next;
        memory::deallocate(payload);
    }
    auto* blocks = retired.blocks;
    while (blocks) {
        auto* next = blocks->next;
        for (auto& row : blocks->rows)
            release_event(row);
        memory::deallocate(blocks);
        blocks = next;
    }
}

// Reports originate in workers. Prepare a new block only at a boundary,
// outside IRQ exclusion, then recheck the live handle in the operation.
template <class Operation> static bool publish_event(Operation operation) {
    bool attempted = false;
    EventBlock* prepared = nullptr;
    for (;;) {
        RetiredEvents retired;
        bool ready, okay = false;
        {
            LockedIrq held(lock);
            if (prepared)
                registry.offer_block(*prepared);
            ready = attempted || !registry.needs_block();
            if (ready) {
                okay = operation();
                retired = registry.retired_events();
            }
        }
        if (ready) {
            release_events(retired);
            return okay;
        }
        attempted = true;
        auto* storage = memory::allocate(sizeof(EventBlock), alignof(EventBlock));
        prepared = storage ? new (storage) EventBlock{} : nullptr;
    }
}

static bool publish(bool ps2, OutputRoute route, const Description& description, Handle& handle,
                    uint64_t parent) {
    auto* storage = memory::allocate(sizeof(Interface), alignof(Interface));
    if (!storage)
        return false;
    auto* item = new (storage) Interface{{}, description, 0, route};
    const bool published = publish_event([&] {
        return ps2 ? registry.publish(ps2_index, *item, handle)
                   : registry.publish_usb(*item, handle);
    });
    if (!published) {
        memory::deallocate(item);
        return false;
    }
    tunix_device_record node{};
    node.kind = TU_DEV_INPUT;
    node.parent = parent;
    node.source = handle.generation;
    node.unit = handle.index;
    node.flags = TU_DEV_F_READY | (ps2 ? TU_DEV_F_PS2 : 0);
    node.class_code = (3u << 16) | (unsigned(description.subclass) << 8) | description.protocol;
    devtree::add(item->tree, node);
    notify_change();
    return true;
}

bool publish_ps2(const Description& description, Handle& handle) {
    return publish(true, {}, description, handle, 0);
}

bool publish_usb(OutputRoute route, const Description& description, Handle& handle,
                 uint64_t parent) {
    return publish(false, route, description, handle, parent);
}

void withdraw(Handle handle) {
    Interface* retired = nullptr;
    if (!publish_event([&] {
            if (!registry.live(handle))
                return false;
            outputs.withdraw(handle, -TU_ENODEV);
            retired = registry.withdraw(handle);
            if (!retired)
                debug::panic("usb", "report sequence exhausted");
            return true;
        }))
        return;
    devtree::remove(retired->tree);
    memory::deallocate(retired);
    notify_change();
}

bool report(Handle handle, const uint8_t* bytes, size_t size, bool ps2) {
    (void)ps2;
    if (!bytes || !size || size > tunix::hid::report_bytes)
        return false;
    ReportPayload* payload = nullptr;
    if (size > Event::inline_bytes) {
        auto* storage = memory::allocate(sizeof(ReportPayload) + size, alignof(ReportPayload));
        if (storage) {
            payload = new (storage) ReportPayload;
            __builtin_memcpy(payload->data(), bytes, size);
        }
    }
    uint64_t event_owner = 0;
    if (!publish_event([&] {
            if (!registry.report(handle, bytes, size, payload))
                return false;
            if (tuning::get(tuning::scheduler_input_wakeup))
                event_owner = physical_reports.owner();
#if TUNIX_SCHED_WAKE_PROFILE
            auto phase = thread::interactive::report;
#if TUNIX_KEY_LATENCY_PROFILE
            if (ps2)
                phase = thread::interactive::ps2_report;
#endif
            thread::interactive::event(registry.last_sequence(), phase);
#endif
            return true;
        })) {
        memory::deallocate(payload);
        return false;
    }
    __atomic_add_fetch(&generation, 1, __ATOMIC_RELEASE);
    changed.wake_latency_sensitive(physical_reports, event_owner);
    return true;
}

bool describe(Handle handle, Description& description) {
    LockedIrq held(lock);
    return registry.describe(handle, description);
}

bool next_interface(unsigned& cursor, Description& description) {
    LockedIrq held(lock);
    return registry.next_interface(cursor, description);
}

Fetch next(Event& event, size_t capacity) {
    Fetch result;
    RetiredEvents retired;
    {
        LockedIrq held(lock);
        result = registry.next(event, capacity);
        retired = registry.retired_events();
    }
    release_events(retired);
    return result;
}

RetiredEvents discard_events() {
    LockedIrq held(lock);
    registry.discard_events();
    return registry.retired_events();
}

uint64_t last_event_sequence() {
    LockedIrq held(lock);
    return registry.last_sequence();
}

thread::WaitQueue& waiters() {
    return changed;
}

bool pending(void*) {
    return registry.pending();
}

long output_submit(uint64_t owner, Outputs::Slot& slot, uint64_t& ticket) {
    if (slot.output.interface.index == ps2_index)
        return -TU_ENOTSUP;
    LockedIrq held(lock);
    auto* interface = registry.lookup(slot.output.interface);
    if (!interface)
        return -TU_ENODEV;
    if (slot.output.bytes > interface->description.output_bytes)
        return -TU_EMSGSIZE;
    // Use Linux usbhid FIFO depths for interrupt OUT and control SET_REPORT.
    // Each live interface pays
    // for its own outstanding requests and releases the charge on collection.
    slot.output.route = interface->route;
    const unsigned capacity = interface->route.interrupt ? 64 : 256;
    if (interface->outstanding_outputs >= capacity || !outputs.submit(owner, slot, ticket))
        return -TU_EAGAIN;
    ++interface->outstanding_outputs;
    return 0;
}

bool output_take(unsigned controller, Output& request) {
    LockedIrq held(lock);
    return outputs.take(controller, request);
}

static void release_charge(const Outputs::Slot& slot) {
    if (auto* interface = registry.lookup(slot.output.interface))
        --interface->outstanding_outputs;
}

void output_complete(uint64_t ticket, long result) {
    Outputs::Slot* retired;
    {
        LockedIrq held(lock);
        if (!outputs.complete(ticket, result, retired))
            debug::panic("usb", "unknown output completion");
        if (retired)
            release_charge(*retired);
    }
    if (retired)
        memory::deallocate(retired);
    notify_change();
}

bool output_collect(uint64_t owner, uint64_t ticket, long& result) {
    Outputs::Slot* retired;
    {
        LockedIrq held(lock);
        retired = outputs.collect(owner, ticket, result);
        if (!retired)
            return false;
        release_charge(*retired);
    }
    memory::deallocate(retired);
    notify_change();
    return true;
}

Outputs::Slot* output_retire(uint64_t owner) {
    LockedIrq held(lock);
    auto* retired = outputs.retire(owner);
    for (auto* p = retired; p; p = p->retired_next)
        release_charge(*p);
    return retired;
}
}
