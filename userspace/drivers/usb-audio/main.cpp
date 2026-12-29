// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "descriptor.hpp"
#include "../../services/build_version.hpp"
#include <tunix/driver/audio_port.hpp>
#include <tunix/service.h>
#include <pthread.h>
#include <new>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>

namespace uac {
using tunix::audio::driver::Port;
using tunix::audio::driver::WaitSet;
using tunix::audio::now;

namespace {
/// Route threads sleep on their own hardware clock and mixer predicates.
/// Only the discovery thread changes the list or destroys a Route.
struct Route : Port {
    Route* next{};
    Choice choice{};
    int bus{}, stopped{}, stop{-1}, fd{-1};
    pthread_t thread{};
    bool started{}, ended{}, present{};
    unsigned pending{}, buffered{};
    uint64_t deadline{}, idle_after{}, capturing{};
    uint16_t* sizes{};
    uint8_t* block{};

    ~Route() {
        if (started) {
            eventfd_write(stop, 1);
            pthread_join(thread, nullptr);
        }
        if (fd >= 0)
            close(fd);
        if (stop >= 0)
            close(stop);
        free(sizes);
        free(block);
    }

    bool start(const tunix_usb_audio_device& device, int mixer) {
        auto& p = choice.pipe;
        config = choice.config;
        snprintf(config.name, sizeof(config.name), "USB Audio %04x:%04x %s %u", device.vendor,
                 device.product, output() ? "out" : "in", p.interface_number);
        sizes = static_cast<uint16_t*>(calloc(p.packets, sizeof(*sizes)));
        // Keep at most one partial capture period plus one maximum-size batch.
        block = static_cast<uint8_t*>(malloc(period_bytes() + size_t(choice.maximum) * p.packets));
        stop = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (!block || !sizes || stop < 0)
            return false;
        for (unsigned i = 0; i < p.packets; ++i)
            sizes[i] = choice.packet_size(i);
        if (const auto error = publish(mixer)) {
            errno = error;
            return false;
        }
        if (const int error = pthread_create(&thread, nullptr, worker, this)) {
            errno = error;
            return false;
        }
        started = present = true;
        printf("usb-audio: %s alt=%u rate=%u channels=%u period=%u packets=%u\n", config.name,
               p.alternate, config.format.rate, config.format.channels, config.period, p.packets);
        return true;
    }

    static void* worker(void* ptr) {
        tunix_sched_set_latency(TU_LATENCY_INTERACTIVE, 0);
        auto& r = *static_cast<Route*>(ptr);
        const int err = r.run_stream();
        if (err && err != ENODEV && err != EPIPE)
            printf("usb-audio: %s stream stopped error=%d\n", r.config.name, err);
        __atomic_store_n(&r.ended, true, __ATOMIC_RELEASE);
        eventfd_write(r.stopped, 1);
        return nullptr;
    }

    /// A short microphone packet is normal. Preserve complete PCM frames
    /// across batches, but never splice an old recording into a new one.
    bool capture(const tunix_usb_audio_batch& b) {
        if (!requested() || b.sequence != run) {
            buffered = 0;
            return true;
        }
        for (unsigned i = 0; i < choice.pipe.packets; ++i)
            if (sizes[i] % choice.stride)
                return false;
        buffered += b.bytes;
        size_t bytes = period_bytes(), offset = 0;
        while (buffered >= bytes) {
            buffered -= bytes;
            if (!complete(block + offset, buffered / choice.stride, b.sequence))
                return false;
            offset += bytes;
        }
        if (offset && buffered)
            memmove(block, block + offset, buffered);
        return true;
    }

    int retire() {
        while (pending) {
            tunix_usb_audio_batch b{};
            if (!output()) {
                b.lengths = uintptr_t(sizes);
                b.bytes = choice.maximum * choice.pipe.packets;
                b.data = uintptr_t(block + buffered);
            }
            if (ioctl(fd, TU_USB_AUDIO_REAP, &b) < 0)
                return errno == EAGAIN ? 0 : errno;
            --pending;
            deadline = now() + 1000000000;
            gaps += b.losses;
            xruns += b.losses != 0;
            if (output() ? !complete(nullptr, pending * config.period, b.sequence) : !capture(b))
                return EPROTO;
        }
        return 0;
    }

    int post() {
        while (pending < choice.pipe.depth) {
            tunix_usb_audio_batch b{};
            if (output()) {
                if (!fetch(block, pending * config.period))
                    break;
                b.lengths = uintptr_t(sizes);
                b.bytes = period_bytes();
                b.data = uintptr_t(block);
            } else if (!requested())
                break;
            b.sequence = run;
            if (ioctl(fd, TU_USB_AUDIO_QUEUE, &b) < 0)
                return errno;
            if (!pending++)
                deadline = now() + 1000000000;
        }
        return 0;
    }

    int run_stream() {
        for (;;) {
            if (auto err = scan())
                return err;
            if (!output() && run != capturing) {
                capturing = run;
                buffered = 0;
            }
            if (auto err = retire())
                return err;
            if (requested() || (output() && link.queue.available() > pending * config.period)) {
                if (fd < 0 && (fd = ioctl(bus, TU_USB_AUDIO_OPEN, &choice.pipe)) < 0)
                    return errno;
                if (auto err = post())
                    return err;
            }
            if (pending || requested())
                idle_after = 0;
            if (fd >= 0 && !requested() && !pending) {
                // Leave playback enabled until any downstream FIFO drains.
                // Capture never posts a new batch without an active request.
                if (output() && !idle_after)
                    idle_after = now() + 2000000000ull * config.capacity / config.format.rate;
                if (now() >= idle_after) {
                    close(fd);
                    fd = -1;
                    idle_after = 0;
                }
            }
            if (pending && now() >= deadline)
                return ETIMEDOUT;
            WaitSet wait;
            if (!pending || pending < choice.pipe.depth)
                wait.include(*this);
            pollfd p[]{{stop, POLLIN, 0}, {link.control, POLLIN, 0}, {fd, POLLIN, 0}};
            if (wait.wait(p, fd >= 0 ? 3 : 2,
                          pending      ? deadline
                          : idle_after ? idle_after
                                       : UINT64_MAX) < 0) {
                if (errno == EINTR)
                    continue;
                return errno;
            }
            if (p[0].revents || p[1].revents || (p[2].revents & ~POLLIN))
                return 0;
        }
    }
};

struct Driver {
    int bus{-1}, mixer{-1}, stopped{-1};
    Route* routes{};

    void prune(bool shutdown = false) {
        for (auto** slot = &routes; *slot;) {
            auto* route = *slot;
            if (!shutdown && route->present && !__atomic_load_n(&route->ended, __ATOMIC_ACQUIRE)) {
                slot = &route->next;
                continue;
            }
            *slot = route->next;
            route->~Route();
            free(route);
        }
    }

    void attach(tunix_usb_audio_device d) {
        void* buffer = malloc(d.bytes);
        if (!buffer)
            return;
        d.data = uintptr_t(buffer);
        const Descriptors all{static_cast<uint8_t*>(buffer), d.bytes};
        if (ioctl(bus, TU_USB_AUDIO_DESCRIBE, &d) == 0 && all.valid()) {
            Descriptors scan = all;
            while (auto* b = scan.next()) {
                if (b[1] != 4 || b[3] || b[5] != 1 || b[6] != 2 || b[4])
                    continue;
                const Choice best = select(d, all, b[2], [this](auto& c) {
                    return ioctl(bus, TU_USB_AUDIO_RATE, &c) == 0 ? c.frequency : 0;
                });
                if (!best.score)
                    continue;
                void* mem = malloc(sizeof(Route));
                if (!mem)
                    break;
                auto* r = new (mem) Route{};
                r->bus = bus;
                r->choice = best;
                r->stopped = stopped;
                if (!r->start(d, mixer)) {
                    printf("usb-audio: publish failed error=%d\n", errno);
                    r->~Route();
                    free(r);
                    continue;
                }
                r->next = routes;
                routes = r;
            }
        }
        free(buffer);
    }

    bool refresh() {
        for (auto* r = routes; r; r = r->next)
            r->present = false;
        tunix_usb_audio_device d{};
        while (ioctl(bus, TU_USB_AUDIO_NEXT, &d) == 0) {
            bool found = false;
            for (auto* r = routes; r; r = r->next)
                if (r->choice.pipe.id == d.id)
                    found = r->present = true;
            if (!found)
                attach(d);
        }
        if (errno != ENOENT)
            return false;
        prune();
        return true;
    }

    bool start() {
        bus = tunix_service_scope(TU_USB_AUDIO_SCOPE);
        mixer = tunix_service_scope(TU_AUDIO_DRIVER_SCOPE);
        stopped = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        return bus >= 0 && mixer >= 0 && stopped >= 0 && !close(3) && !tunix_cap_enter() &&
               refresh();
    }

    bool run() {
        for (;;) {
            pollfd p[]{{4, POLLIN, 0}, {bus, POLLIN, 0}, {stopped, POLLIN, 0}};
            if (poll(p, 3, -1) < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            if (p[0].revents)
                return true;
            if (p[2].revents) {
                eventfd_t value{};
                eventfd_read(stopped, &value);
                prune();
            }
            if (p[1].revents && ((p[1].revents & ~POLLIN) || !refresh()))
                return false;
        }
    }
};
} // namespace
} // namespace uac

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "usb-audio-drv"))
        return 0;
    if (argc != 3 || strcmp(argv[1], "--service-provider") ||
        tunix_service_role() != TU_ROLE_USB_AUDIO_DRIVER)
        return 77;
    uac::Driver d;
    if (!d.start() || write(5, "\1", 1) != 1) {
        printf("usb-audio: startup failed error=%d\n", errno);
        return 1;
    }
    close(5);
    const bool ok = d.run();
    d.prune(true);
    return ok ? 0 : 1;
}
