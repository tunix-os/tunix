// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../build_version.hpp"
#include "layout.hpp"
#include "link.hpp"
#include "seat_link.hpp"
#include "hid/evdev.hpp"
#include <tunix/service.h>
#include <tunix/internal/hid_limits.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <new>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

namespace {
struct Device {
    Device* next = nullptr;
    tunix_input_handle handle{};
    input::hid::Keyboard keyboard;
    input::hid::Keys keys;
    uint64_t output = 0;
    uint16_t led_bytes = 0;
    uint8_t applied_leds = 255, pending_leds = 0, led_id = 0;
    uint8_t buttons = 0;
    bool active = false;
};

Device* devices;

Device*& device_link(unsigned index) {
    auto* link = &devices;
    while (*link && (*link)->handle.index != index)
        link = &(*link)->next;
    return *link;
}

input::Layout layout;
input::Link terminal_link;
input::SeatLink seat_link;
input::hid::Keys pressed;
bool switch_chord;
uint8_t buttons;
bool had_peer = false;

struct PendingOutput {
    PendingOutput* next;
    uint64_t ticket;
};

PendingOutput* orphan_outputs;

void forget(Device*& link) {
    auto* device = link;
    link = device->next;
    const auto ticket = device->output;
    device->~Device();
    if (ticket) {
        // Reuse the retired allocation until collection. Detach never needs
        // memory to remember a ticket that the kernel has already issued.
        static_assert(sizeof(PendingOutput) <= sizeof(Device));
        static_assert(alignof(PendingOutput) <= alignof(Device));
        orphan_outputs = new (device) PendingOutput{orphan_outputs, ticket};
    } else {
        free(device);
    }
}

uint64_t now() {
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        return 0;
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

bool switch_console(void*, unsigned index) {
    const uint8_t value = index;
    return !seat_link.text() || terminal_link.emit(&value, 1, TU_INPUT_VT_SELECT);
}

bool emit(void*, const uint8_t* data, size_t bytes) {
    return !seat_link.text() || terminal_link.emit(data, bytes);
}

void lose() {
    layout.reset();
    for (auto* device = devices; device; device = device->next) {
        device->keys = {};
        device->buttons = 0;
        device->keyboard.reset();
    }
    pressed = {};
    buttons = 0;
    switch_chord = false;
    seat_link.emit(TU_SEAT_RESET, now() / 1000000);
    terminal_link.lost();
}

void attach(const tunix_input_description& description) {
    auto& link = device_link(description.handle.index);
    if (link)
        forget(link);
    auto* storage = malloc(sizeof(Device));
    if (!storage)
        exit(3);
    auto& d = *new (storage) Device{};
    d.next = devices;
    devices = &d;
    d.handle = description.handle;
    d.active = d.keyboard.parse(description.descriptor, description.report_bytes);
    printf("input: interface=%u generation=%llu descriptor-bytes=%u keyboard=%u pointer=%u\n",
           description.handle.index, (unsigned long long)description.handle.generation,
           description.report_bytes, unsigned(d.keyboard.has_keyboard()),
           unsigned(d.keyboard.has_pointer()));
    if (!d.active)
        return;
    for (unsigned id = 0; id < 256; ++id) {
        const auto bytes = d.keyboard.leds_size(id);
        if (!bytes)
            continue;
        // One LED output report per keyboard is the initial supported policy.
        if (d.led_bytes) {
            d.led_bytes = 0;
            break;
        }
        d.led_id = id;
        d.led_bytes = bytes;
    }
}

void inventory() {
    while (devices)
        forget(devices);
    tunix_input_description description{};
    while (!tunix_input_service(TU_INPUT_ENUMERATE, &description))
        attach(description);
}

void merge(bool deliver = true) {
    input::hid::Keys keys;
    for (auto* d = devices; d; d = d->next)
        if (d->active)
            for (unsigned i = 0; i < 4; ++i)
                keys.words[i] |= d->keys.words[i];
    const auto time = now();
    const bool f12 = keys.contains(69);
    if (!f12)
        switch_chord = false;
    if (!deliver) {
        pressed = keys;
        layout.synchronize(keys);
        return;
    }
    if (f12 && !pressed.contains(69) && !switch_chord &&
        (keys.contains(0xe0) || keys.contains(0xe4)) &&
        (keys.contains(0xe2) || keys.contains(0xe6))) {
        switch_chord = !tunix_input_service(TU_INPUT_SWITCH_GRAPHICAL, nullptr);
    }
    if (switch_chord)
        keys.unset(69);
    if (seat_link.active()) {
        // Publish modifier transitions first when the hardware reports a
        // modifier and ordinary key in the same sample.
        for (unsigned phase = 0; phase < 2; ++phase) {
            const unsigned first = phase ? 0 : 0xe0, end = phase ? 256 : 0xe8;
            for (unsigned usage = first; usage < end; ++usage) {
                if (phase && usage >= 0xe0 && usage < 0xe8)
                    continue;
                const auto code = input::hid::evdev_key[usage];
                if (code && pressed.contains(usage) != keys.contains(usage)) {
#if TUNIX_SCHED_WAKE_PROFILE
                    // Join the isolated benchmark's key-down transition to the
                    // original kernel report. No key value is stored.
                    if (keys.contains(usage))
                        tunix_input_service(TU_INPUT_TRACE_PUBLISH,
                                            reinterpret_cast<void*>(terminal_link.trace_id));
#endif
                    const bool down = keys.contains(usage);
                    uint64_t trace = 0;
#if TUNIX_KEY_LATENCY_PROFILE
                    if (down)
                        trace = terminal_link.trace_id;
#endif
                    seat_link.emit(TU_SEAT_KEY, time / 1000000, code, down, trace);
                }
            }
        }
    }
    pressed = keys;
    layout.switch_console = switch_console;
    if (!layout.update(keys, time, emit, nullptr))
        lose();
}

void merge_pointer(uint64_t time, bool deliver = true) {
    uint8_t current = 0;
    for (auto* device = devices; device; device = device->next)
        current |= device->buttons;
    const unsigned changed = current ^ buttons;
    for (unsigned button = 0; button < 8; ++button) {
        const unsigned mask = 1u << button;
        if (deliver && (changed & mask))
            seat_link.emit(TU_SEAT_BUTTON, time / 1000000, 0x110 + button, bool(current & mask));
    }
    buttons = current;
}

void pointer_report(Device& device, const uint8_t* report, unsigned bytes, bool deliver) {
    input::hid::PointerReport event;
    const auto result = device.keyboard.pointer(report, bytes, event);
    if (result == input::hid::Result::malformed) {
        lose();
        return;
    }
    if (result != input::hid::Result::changed)
        return;
    const auto time = now();
    if (deliver && (event.absolute_x >= 0 || event.absolute_y >= 0))
        seat_link.emit(TU_SEAT_MOTION_ABSOLUTE, time / 1000000, event.absolute_x, event.absolute_y);
    if (deliver && (event.x || event.y))
        seat_link.emit(TU_SEAT_MOTION, time / 1000000, event.x, event.y);
    if (deliver && (event.pan || event.wheel))
        seat_link.emit(TU_SEAT_SCROLL, time / 1000000, event.pan,
                       event.wheel == INT32_MIN ? INT32_MAX : -event.wheel);
    device.buttons = event.buttons;
    if (event.buttons != buttons)
        merge_pointer(time, deliver);
}

bool outputs() {
    auto** link = &orphan_outputs;
    while (*link) {
        auto* pending = *link;
        tunix_input_output_buffer output{};
        output.ticket = pending->ticket;
        if (tunix_input_service(TU_INPUT_OUTPUT_RESULT_BUFFERED, &output)) {
            if (errno != EAGAIN)
                return false;
            link = &pending->next;
        } else {
            *link = pending->next;
            free(pending);
        }
    }
    for (auto* device = devices; device; device = device->next) {
        auto& d = *device;
        if (!d.active || !d.led_bytes)
            continue;
        tunix_input_output_buffer output{};
        if (d.output) {
            output.ticket = d.output;
            if (tunix_input_service(TU_INPUT_OUTPUT_RESULT_BUFFERED, &output)) {
                if (errno == EAGAIN)
                    continue;
                return false;
            }
            d.output = 0;
            if (output.result) {
                printf("input: LED request failed interface=%u result=%ld\n", d.handle.index,
                       (long)output.result);
                d.led_bytes = 0;
                continue;
            }
            if (d.applied_leds == 255)
                printf("input: LED output ready interface=%u\n", d.handle.index);
            d.applied_leds = d.pending_leds;
#if TUNIX_USB_RUNTIME_TEST
            printf("input-test: LED completion generation=%llu\n",
                   (unsigned long long)d.handle.generation);
#endif
        }
        if (d.applied_leds == layout.leds())
            continue;
        output = {};
        output.handle = d.handle;
        output.report_id = d.led_id;
        uint8_t small[64];
        auto* data =
            d.led_bytes <= sizeof(small) ? small : static_cast<uint8_t*>(malloc(d.led_bytes));
        if (!data)
            return false;
        output.bytes = d.keyboard.leds(d.led_id, layout.leds(), data, d.led_bytes);
        output.data_address = uintptr_t(data);
        const auto error = !output.bytes                                            ? EMSGSIZE
                           : tunix_input_service(TU_INPUT_OUTPUT_BUFFERED, &output) ? errno
                                                                                    : 0;
        if (data != small)
            free(data);
        if (error) {
            if (error == EAGAIN)
                continue;
            if (error == ENODEV || error == ENOTSUP || error == EMSGSIZE) {
                d.led_bytes = 0;
                continue;
            }
            return false;
        }
        d.output = output.ticket;
        d.pending_leds = layout.leds();
    }
    return true;
}
}

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "input-srv"))
        return 0;
    if (tunix_service_role() != TU_ROLE_INPUT || tunix_input_service(TU_INPUT_BIND, nullptr))
        return 1;
    setvbuf(stdout, nullptr, _IONBF, 0);
    inventory();
    puts("input: signed USB report consumer ready");
#if TUNIX_USB_RUNTIME_TEST
    if (!terminal_link.connect())
        return 8;
    const auto child = fork();
    if (child < 0)
        return 8;
    if (!child) {
        const bool closed = !__atomic_load_n(&terminal_link.control->open, __ATOMIC_ACQUIRE) &&
                            !__atomic_load_n(&terminal_link.control->identity, __ATOMIC_ACQUIRE);
        tunix_input_event denied{};
        const bool refused = tunix_input_service(TU_INPUT_NEXT, &denied) == -1 && errno == EPERM;
        tunix_input_wait wait{};
        const bool wait_refused =
            tunix_input_service(TU_INPUT_WAIT_LATENCY_SENSITIVE, &wait) == -1 && errno == EPERM;
        _exit(closed && refused && wait_refused ? 0 : 1);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return 8;
    puts("input-test: fork inherited closed mappings and no raw-input authority");
    // Tell init the fork child has been collected before its retirement test.
    // Link readiness alone can become visible while that child is still alive.
    if (kill(getpid(), SIGSTOP))
        return 8;
#endif
    uint8_t inline_report[64];
    auto* report = inline_report;
    // Exercise the negotiated retry on a real keyboard report in the VM fixture.
    unsigned report_capacity = TUNIX_USB_RUNTIME_TEST ? 1 : sizeof(inline_report);
    for (;;) {
        tunix_input_wait observation{};
        const auto previous_route = seat_link.route.generation;
        if (!seat_link.observe(observation)) {
            if (errno == EAGAIN || errno == EINTR)
                continue;
            return 2;
        }
        if (seat_link.route.generation != previous_route)
            layout.synchronize(pressed);
        if (!terminal_link.connect())
            return 7;
        __atomic_store_n(&terminal_link.producer->wake_capable, 1u, __ATOMIC_RELEASE);
        const bool connected = terminal_link.open();
        if (connected != had_peer) {
            lose();
            had_peer = connected;
        }
        unsigned drained = 0;
        for (; drained < 64; ++drained) {
            tunix_input_event_buffer event{uintptr_t(report), report_capacity, 0, {}, 0, 0, 0};
            if (tunix_input_service(TU_INPUT_NEXT_BUFFERED, &event)) {
                if (errno == EAGAIN)
                    break;
                if (errno == EMSGSIZE && event.bytes > report_capacity &&
                    event.bytes <= tunix::hid::report_bytes) {
                    auto* larger = static_cast<uint8_t*>(malloc(event.bytes));
                    if (!larger)
                        return 3;
                    if (report != inline_report)
                        free(report);
                    report = larger;
                    report_capacity = event.bytes;
                    continue; // The same report is still queued.
                }
                return 2;
            }
#if TUNIX_SCHED_WAKE_PROFILE
            terminal_link.trace_id = event.sequence;
#endif
            const bool deliver = event.sequence > seat_link.route.discard_through;
            if (event.kind == TU_INPUT_LOST) {
                lose();
                inventory();
                continue;
            }
            auto& link = device_link(event.handle.index);
            if (event.kind == TU_INPUT_ATTACHED) {
                tunix_input_description description{};
                description.handle = event.handle;
                if (!tunix_input_service(TU_INPUT_DESCRIBE, &description))
                    attach(description);
                else if (errno != ENOENT)
                    return 4;
            } else if (event.kind == TU_INPUT_DETACHED) {
                if (link && link->handle.generation == event.handle.generation) {
                    forget(link);
                    merge(deliver);
                    merge_pointer(now(), deliver);
                }
#if TUNIX_USB_RUNTIME_TEST
                tunix_input_description stale{};
                stale.handle = event.handle;
                if (tunix_input_service(TU_INPUT_DESCRIBE, &stale) != -1 || errno != ENOENT)
                    return 5;
                printf("input-test: stale generation=%llu rejected\n",
                       (unsigned long long)event.handle.generation);
#endif
            } else if (event.kind == TU_INPUT_REPORT && link && link->active &&
                       link->handle.generation == event.handle.generation) {
                auto& d = *link;
                const auto result = d.keyboard.report(report, event.bytes, d.keys);
                if (result == input::hid::Result::changed)
                    merge(deliver);
                else if (result == input::hid::Result::malformed)
                    lose();
                if (d.keyboard.has_pointer())
                    pointer_report(d, report, event.bytes, deliver);
#if TUNIX_USB_RUNTIME_TEST
                printf("input-test: report generation=%llu bytes=%u\n",
                       (unsigned long long)event.handle.generation, event.bytes);
#endif
            }
        }
#if TUNIX_SCHED_WAKE_PROFILE
        terminal_link.trace_id = 0;
#endif
        if (seat_link.active() && seat_link.resync && !seat_link.count)
            seat_link.emit(TU_SEAT_RESET, now() / 1000000);
        // Let the compositor run while this worker handles LED completions
        // and terminal repeat. The bounded report batch still sends together.
        seat_link.flush();
        if (!outputs())
            return 6;
        if (!layout.tick(now(), emit, nullptr)) {
            lose();
            seat_link.flush();
        }
        if (drained == 64)
            continue;
        observation.deadline_ns = layout.repeat_deadline();
        if (seat_link.active() && seat_link.resync) {
            const auto retry =
                now() + 4000000; // Recover a full event queue even if the device falls quiet.
            if (retry < observation.deadline_ns)
                observation.deadline_ns = retry;
        }
        if (tunix_input_service(TU_INPUT_WAIT_LATENCY_SENSITIVE, &observation) && errno != EINTR)
            return 2;
    }
}
