#include <kernel/keyboard.hpp>
#include <kernel/ps2_decoder.hpp>
#include <kernel/terminal.hpp>
#include <kernel/irq.hpp>
#include <kernel/clock.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/debug.hpp>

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
Decoder decoder;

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
            decoder.reset();
            terminal::lost_input();
            // After a dropped byte, surviving prefixes cannot establish modifier
            // state reliably. Discard this batch and start with the next IRQ.
            continue;
        }
        for (size_t i = 0; i < count; ++i)
            if (const auto value = decoder.feed(bytes[i]); value >= 0)
                terminal::input(char(value));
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
    auto* thread = thread::create(worker, nullptr, {0});
    // Driver is permanent: its creator reference and route storage remain owned
    // by the kernel. Opening/closing a terminal never starts/stops this worker.
    ready = thread && keyboard_command(0xf4) && command(0x60) &&
            send(uint8_t((configuration & ~0x10u) | 1u)) && irq::unmask(*route);
    if (!ready) {
        command(0xad);
        irq::mask(*route);
        KLOG(warning, "keyboard", "PS/2 IRQ activation failed");
        return false;
    }
    KLOG(info, "keyboard", "PS/2 set 2, US layout, GSI=%u ready", uint64_t(gsi));
    return true;
}
}
