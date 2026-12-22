// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/keyboard.hpp>
#include <kernel/ps2_keys.hpp>
#include <kernel/usb/runtime.hpp>
#include <kernel/terminal.hpp>
#include <kernel/irq.hpp>
#include <kernel/clock.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/debug.hpp>
#include <kernel/interactive_profile.hpp>

namespace kernel::keyboard {
namespace {
constexpr uint16_t data_port = 0x60, status_port = 0x64;
constexpr size_t capacity = 256;
SpinLock input_lock;
thread::WaitQueue events;
uint8_t raw[capacity]{};
size_t head = 0, pending = 0;
bool overflow = false;
irq::Route* route = nullptr;
KeyState key_state;
usb::runtime::Handle input_handle;

bool publish_input() {
    // A synthesized descriptor describes the normalized snapshot, not hardware.
    static constexpr uint8_t descriptor[]{
        5,    1,    9, 6,    0xa1, 1,    5,    7,    0x19, 0xe0, 0x29, 0xe7, 0x15, 0,    0x25,
        1,    0x75, 1, 0x95, 8,    0x81, 2,    0x75, 8,    0x95, 1,    0x81, 1,    0x15, 0,
        0x26, 0xff, 0, 0x19, 0,    0x2a, 0xff, 0,    0x75, 8,    0x95, 6,    0x81, 0,    0xc0};
    usb::runtime::Description description;
    description.subclass = 1;
    description.protocol = 1;
    description.endpoint = 0x81;
    description.packet_bytes = 8;
    description.report_bytes = sizeof(descriptor);
    for (unsigned i = 0; i < sizeof(descriptor); ++i)
        description.descriptor[i] = descriptor[i];
    return usb::runtime::publish_ps2(description, input_handle);
}

void input_snapshot() {
    uint8_t report[8];
    key_state.report(report);
    if (!usb::runtime::report(input_handle, report, sizeof(report), true))
        debug::panic("keyboard", "lost normalized input publication");
}

bool input_empty() {
    const auto deadline = clock::now() + 100000000;
    do {
        if (!(x86::in8(status_port) & 2))
            return true;
        x86::pause();
    } while (clock::now() < deadline);
    return false;
}

bool command(uint8_t value) {
    if (!input_empty())
        return false;
    x86::out8(status_port, value);
    return true;
}

bool send(uint8_t value) {
    if (!input_empty())
        return false;
    x86::out8(data_port, value);
    return true;
}

bool receive(uint8_t& value) {
    const auto deadline = clock::now() + 100000000;
    do {
        const auto status = x86::in8(status_port);
        if (status & 1) {
            const auto byte = x86::in8(data_port);
            if (status & 0xe0)
                continue; // AUX, timeout and parity bytes are not keyboard replies.
            value = byte;
            return true;
        }
        x86::pause();
    } while (clock::now() < deadline);
    return false;
}

bool keyboard_command(uint8_t value) {
    for (unsigned retry = 0; retry < 3; ++retry) {
        uint8_t reply;
        if (!send(value) || !receive(reply))
            return false;
        if (reply == 0xfa)
            return true;
        if (reply != 0xfe)
            return false;
    }
    return false;
}

void drain() {
    for (unsigned i = 0; i < capacity && (x86::in8(status_port) & 1); ++i)
        (void)x86::in8(data_port);
}

void interrupt(void*) {
#if TUNIX_KEY_LATENCY_PROFILE
    // Linux probes i8042_interrupt at entry too. Bytes drained by this IRQ
    // share its origin, including the final byte of a set-2 break sequence.
    const auto arrival = clock::now();
#endif
    // Stable, preallocated storage only. Keep port draining bounded, publish
    // before waking, and leave LAPIC EOI to the IRQ core.
    {
        LockedIrq guard(input_lock);
        for (unsigned i = 0; i < capacity; ++i) {
            const auto status = x86::in8(status_port);
            if (!(status & 1))
                break;
            const auto byte = x86::in8(data_port);
            if (status & 0x20)
                continue;
            if ((status & 0xc0) || pending == capacity) {
                overflow = true;
                continue;
            }
#if TUNIX_KEY_LATENCY_PROFILE
            // Diagnostic driver-entry stamp. Sequence zero is reserved by
            // the trace writer, so encode the byte plus one.
            thread::interactive::event(uint64_t(byte) + 1, thread::interactive::ps2_byte, arrival);
#endif
            raw[(head + pending++) % capacity] = byte;
        }
    }
    events.wake_one();
}

bool available(void*) {
    LockedIrq guard(input_lock);
    return pending || overflow;
}

void worker(void*) {
    thread::verify_migratable_worker("ps2");
    for (;;) {
        events.wait(available, nullptr);
        uint8_t bytes[capacity];
        size_t count;
        bool lost;
        {
            LockedIrq guard(input_lock);
            lost = overflow;
            overflow = false;
            count = pending;
            for (size_t i = 0; i < count; ++i)
                bytes[i] = raw[(head + i) % capacity];
            head = (head + count) % capacity;
            pending = 0;
        }
        if (lost) {
            key_state.reset();
            input_snapshot();
            terminal::lost_input();
            // After a dropped byte, surviving prefixes cannot establish modifier
            // state reliably. Discard this batch and start with the next IRQ.
            continue;
        }
        for (size_t i = 0; i < count; ++i) {
            if (key_state.feed(bytes[i]))
                input_snapshot();
        }
    }
}
}

bool initialize() {
    const auto& platform = acpi::platform();
    // ACPI's hardware-reduced platforms have no legacy controller. Old FADT
    // revisions cannot describe absence reliably, so allow a bounded probe.
    if ((platform.fadt_flags & (1u << 20)) ||
        (platform.has_fadt && platform.boot_architecture && !(platform.boot_architecture & 2))) {
        KLOG(warning, "keyboard", "firmware reports no PS/2 controller");
        return false;
    }
    bool ready = command(0xad) && command(0xa7); // Disable keyboard and auxiliary port.
    drain();
    uint8_t configuration = 0, reply = 0;
    ready = ready && command(0x20) && receive(configuration);
    configuration = uint8_t((configuration & ~0x43u) | 0x20u); // No IRQs/translation; AUX disabled.
    ready = ready && command(0x60) && send(configuration);
    ready = ready && command(0xaa) && receive(reply) && reply == 0x55;
    // Controller self-test can reset its configuration. Restore the known mode.
    ready = ready && command(0x60) && send(configuration);
    ready = ready && command(0xab) && receive(reply) && reply == 0;
    ready = ready && command(0xae) && keyboard_command(0xf5) && keyboard_command(0xf0) &&
            keyboard_command(2);
    if (!ready) {
        command(0xad);
        KLOG(warning, "keyboard", "PS/2 initialization failed; input unavailable");
        return false;
    }
    uint32_t gsi = 1;
    uint16_t flags = 0;
    for (size_t i = 0; i < platform.override_count; ++i)
        if (platform.overrides[i].source == 1) {
            gsi = platform.overrides[i].gsi.value;
            flags = platform.overrides[i].flags;
        }
    route = irq::create({gsi}, ((flags >> 2) & 3) == 3, (flags & 3) == 3, interrupt, nullptr);
    if (!route) {
        command(0xad);
        return false;
    }
    if (!publish_input()) {
        command(0xad);
        irq::mask(*route);
        return false;
    }
    auto* thread = thread::create(worker, nullptr);
    // Driver is permanent: its creator reference and route storage remain owned
    // by the kernel. Opening/closing a terminal never starts/stops this worker.
    ready = thread && keyboard_command(0xf4) && command(0x60) &&
            send(uint8_t((configuration & ~0x10u) | 1u)) && irq::unmask(*route);
    if (!ready) {
        command(0xad);
        irq::mask(*route);
        usb::runtime::withdraw(input_handle);
        KLOG(warning, "keyboard", "PS/2 IRQ activation failed");
        return false;
    }
    KLOG(info, "keyboard", "PS/2 set 2, input-srv snapshots, GSI=%u ready", uint64_t(gsi));
    return true;
}
}
