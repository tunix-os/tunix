#include "../build_version.hpp"
#include "layout.hpp"
#include "link.hpp"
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
    return terminal_link.emit(&value, 1, TU_INPUT_VT_SELECT);
}

bool emit(void*, const uint8_t* data, size_t bytes) {
    return terminal_link.emit(data, bytes);
}

void lose() {
    layout.reset();
    for (auto* device = devices; device; device = device->next) {
        device->keys = {};
        device->keyboard.reset();
    }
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
    printf("input: interface=%u generation=%llu descriptor-bytes=%u keyboard=%u\n",
           description.handle.index, (unsigned long long)description.handle.generation,
           description.report_bytes, unsigned(d.active));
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

void merge() {
    input::hid::Keys keys;
    for (auto* d = devices; d; d = d->next)
        if (d->active)
            for (unsigned i = 0; i < 4; ++i)
                keys.words[i] |= d->keys.words[i];
    layout.switch_console = switch_console;
    if (!layout.update(keys, now(), emit, nullptr))
        lose();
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
                printf("input: LED request failed interface=%u result=%ld\n",
                       d.handle.index, (long)output.result);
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
        auto* data = d.led_bytes <= sizeof(small) ? small : static_cast<uint8_t*>(malloc(d.led_bytes));
        if (!data)
            return false;
        output.bytes = d.keyboard.leds(d.led_id, layout.leds(), data, d.led_bytes);
        output.data_address = uintptr_t(data);
        const auto error = !output.bytes ? EMSGSIZE
                           : tunix_input_service(TU_INPUT_OUTPUT_BUFFERED, &output) ? errno : 0;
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
        _exit(closed && refused ? 0 : 1);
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
        if (tunix_input_service(TU_INPUT_OBSERVE, &observation))
            return 2;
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
                    merge();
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
                    merge();
                else if (result == input::hid::Result::malformed)
                    lose();
#if TUNIX_USB_RUNTIME_TEST
                printf("input-test: report generation=%llu bytes=%u\n",
                       (unsigned long long)event.handle.generation, event.bytes);
#endif
            }
        }
#if TUNIX_SCHED_WAKE_PROFILE
        terminal_link.trace_id = 0;
#endif
        if (!outputs())
            return 6;
        if (!layout.tick(now(), emit, nullptr))
            lose();
        if (drained == 64)
            continue;
        observation.deadline_ns = layout.repeat_deadline();
        if (tunix_input_service(TU_INPUT_WAIT, &observation) && errno != EINTR)
            return 2;
    }
}
