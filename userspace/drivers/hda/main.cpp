// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "codec.hpp"
#include "../../services/build_version.hpp"
#include <tunix/driver/audio_port.hpp>
#include <tunix/audio_device.h>
#include <tunix/device_regions.h>
#include <tunix/service.h>
#include <sched.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/ioctl.h>

namespace sound::hda {
namespace {
using tunix::audio::now;
using tunix::audio::driver::WaitSet;

bool operation(int fd, unsigned op, tunix_device_request& r, uint64_t argument = 0) {
    r = {};
    r.version = TUNIX_DEVICE_VERSION;
    r.size = sizeof(r);
    r.operation = op;
    r.argument = argument;
    return ioctl(fd, TUNIX_DEVICE_IOCTL, &r) == 0;
}

bool stream_control(uint64_t command) {
    tunix_device_request reply;
    return operation(0, TUNIX_DEVICE_AUDIO_CONTROL, reply, command);
}

struct Stream : tunix::audio::driver::Port {
    unsigned index{}, wire{};
    volatile const uint8_t* regs{};
    uint8_t* pcm{};
    unsigned head{}, filled{};
    uint64_t interval{}, last{}, producer{}, idle_after{};
    bool current_silent{};
    bool running{}, stalled{};

    bool configure(int mixer, unsigned number, uint16_t format, uint32_t direction,
                   volatile const uint8_t* registers, uint8_t* samples, const DisplayPin& pin,
                   const char* name) {
        index = number;
        wire = format;
        regs = registers;
        pcm = samples + index * area;
        config.direction = direction;
        const auto channels = stride(wire) / 2;
        config.format = {rate(wire), channels, TU_AUDIO_S16, channels == 2 ? 3u : 4u};
        config.period = tunix::hda::period_bytes(wire) / stride(wire);
        config.capacity = config.period * periods;
        interval = 1000000000ull * config.period / config.format.rate;
        snprintf(config.name, sizeof(config.name), "HDA %s %u:%u", name, pin.address, pin.id);
        if (const auto e = publish(mixer)) {
            errno = e;
            return false;
        }
        printf("hda: %s index=%u rate=%u channels=%u period=%u\n", config.name, index,
               config.format.rate, channels, config.period);
        return true;
    }

    bool halt() {
        if (running && !stream_control(stop(index)))
            return false;
        running = false;
        head = filled = 0;
        current_silent = false;
        idle_after = last = 0;
        memset(pcm, 0, periods * period_bytes());
        return true;
    }

    bool advance(uint64_t t) {
        if (!running)
            return true;
        const auto b = period_bytes();
        const auto pos = *reinterpret_cast<volatile const uint32_t*>(regs + position(index));
        if (pos >= b * periods || (regs[base(index) + 3] & 0x18)) // FIFO/descriptor error
            return false;
        // If the driver was descheduled for an entire ring we cannot infer
        // wrap count from LPIB. Do not replay possibly delivered samples.
        if (t - last >= interval * periods) {
            if (stalled)
                return false;
            stalled = true;
            const auto outstanding = filled;
            ++xruns;
            ++gaps;
            if (!halt())
                return false;
            if (output() && outstanding &&
                (link.queue.advance(outstanding * config.period) || link.queue.event.publish()))
                return false;
            return true;
        }
        const auto completed = unsigned(pos / b);
        // Observe DMA only after reading the controller's published position.
        asm volatile("lfence" ::: "memory");
        while (head != completed) {
            stalled = false;
            last = t;
            auto* slot = pcm + head * b;
            if (output()) {
                if (current_silent)
                    current_silent = false;
                else if (filled) {
                    --filled;
                    if (!complete(nullptr, filled * config.period, producer))
                        return false;
                }
                // A missing future period must play silence instead of
                // repeating samples that have already gone to the speaker.
                memset(slot, 0, b);
            } else if (!complete(slot, 0, producer))
                return false;
            head = (head + 1) % periods;
        }
        return true;
    }

    bool process(WaitSet& wait, uint64_t& deadline) {
        if (scan())
            return false;
        const auto t = now();
        if (!output() && running && (!requested() || producer != run) && !halt())
            return false;
        if (!advance(t))
            return false;
        if (output()) {
            // The DMA position leads audible output. Run out the downstream
            // FIFO on silence for two ring durations before disabling a quiet
            // route. If more audio arrives, skip the period already in flight.
            if (running && !filled) {
                if (!idle_after) {
                    if (requested())
                        ++xruns;
                    idle_after = t + 2 * periods * interval;
                }
                current_silent = true;
                if (t >= idle_after && !halt())
                    return false;
            }
            while (filled + current_silent < periods &&
                   fetch(pcm + ((head + current_silent + filled) % periods) * period_bytes(),
                         filled * config.period))
                ++filled;
            if (filled)
                idle_after = 0;
            // A single buffer must still play for a one-period drained stream.
            if (!running && filled &&
                (filled >= 2 || !requested() || (last && t >= last + interval))) {
                asm volatile("sfence" ::: "memory");
                if (!stream_control(start(index, wire)))
                    return false;
                running = true;
                producer = run;
                last = now();
            } else if (!running && filled) {
                if (!last)
                    last = t;
                if (last + interval < deadline)
                    deadline = last + interval;
            }
        } else if (requested() && !running) {
            if (!stream_control(start(index, wire)))
                return false;
            running = true;
            last = now();
            producer = run;
        }
        if (running) {
            const auto watchdog = t + 2 * interval;
            if (watchdog < deadline)
                deadline = watchdog;
        }
        wait.include(*this);
        return true;
    }
};

// The PCM thread owns a published stream from add to remove. Only the
// control thread touches ELD or negotiates mappings. Synchronous handoff
// occurs on topology changes, never for an individual audio period.
struct Route {
    Stream stream;
    DisplayPin pin;
    Eld active;
    unsigned index{};
};

class Controller {
    Route* routes_{};
    int mixer_ = -1;
    pollfd* fds_{};
    unsigned count_{};
    volatile const uint8_t* regs_{};
    uint8_t* pcm_{};
    bool display_{};
    int updates_[2]{-1, -1};

    bool switch_route(unsigned slot, bool add) {
        uint32_t message = slot * 2 + add, ack;
        return write(updates_[0], &message, sizeof(message)) == sizeof(message) &&
               read(updates_[0], &ack, sizeof(ack)) == sizeof(ack) && ack == message;
    }

    bool update() {
        uint32_t message;
        if (read(updates_[1], &message, sizeof(message)) != sizeof(message))
            return false;
        const auto slot = message / 2;
        if (slot >= count_)
            return false;
        auto& route = routes_[slot];
        auto& f = fds_[3 + slot];
        if (message & 1)
            f = {route.stream.link.control, POLLIN, 0};
        else {
            if (!route.stream.halt())
                return false;
            f = {-1, 0, 0};
        }
        return write(updates_[1], &message, sizeof(message)) == sizeof(message);
    }

    bool refresh(unsigned slot) {
        auto& route = routes_[slot];
        const auto& pin = route.pin;
        Eld next;
        if (!pin.read(*this, next))
            return false;
        if (next == route.active)
            return true;
        auto& s = route.stream;
        if (s.link.control >= 0) {
            if (!switch_route(slot, false) || !pin.set(*this, {}, 0))
                return false;
            s.~Stream();
            new (&s) Stream{};
        }
        route.active = {};
        const auto wire = choose_format(pin.support & next.supported(), true);
        if (!wire)
            return true;
        Eld check;
        if (!pin.read(*this, check))
            return false;
        if (!(next == check))
            return true;
        if (!pin.set(*this, next, wire) || !pin.read(*this, check))
            return false;
        if (!(next == check))
            return pin.set(*this, {}, 0);
        char monitor[17], label[32];
        next.label(monitor);
        snprintf(label, sizeof(label), "%s %s", next.dp() ? "DP" : "HDMI", monitor);
        if (!s.configure(mixer_, route.index, wire, TU_AUDIO_PLAYBACK, regs_, pcm_, pin, label))
            return false;
        route.active = next;
        return switch_route(slot, true);
    }

    static void* monitor(void* argument) {
        auto& c = *static_cast<Controller*>(argument);
        const timespec interval{0, 500000000};
        for (;;) {
            for (unsigned i = 0; i < c.count_; ++i)
                if (c.routes_[i].pin.support && !c.refresh(i)) {
                    close(c.updates_[0]);
                    return nullptr;
                }
            // Immediate-command mode has no unsolicited response ring.
            // Only controllers with display pins need a topology poll.
            nanosleep(&interval, nullptr);
        }
    }

public:
    bool transfer(uint32_t value, uint32_t& response) {
        tunix_device_request reply;
        if (!operation(0, TUNIX_DEVICE_AUDIO_CONTROL, reply, command(Control::verb, value)))
            return false;
        response = reply.sequence;
        return true;
    }

    bool setup() {
        mixer_ = tunix_service_scope(TU_AUDIO_DRIVER_SCOPE);
        if (mixer_ < 0 || close(3) || tunix_cap_enter())
            return false;
        tunix_device_request grant, active, info, window;
        if (!operation(0, TUNIX_DEVICE_PREPARE, grant) ||
            !operation(0, TUNIX_DEVICE_ACTIVATE, active) ||
            !operation(0, TUNIX_DEVICE_AUDIO_INFO, info) ||
            !operation(0, TUNIX_DEVICE_REGION_INFO, window) ||
            !operation(0, TUNIX_DEVICE_START_IO, active))
            return false;
        const auto caps = uint16_t(info.argument);
        const auto count = streams(caps);
        if (!count || window.flags || !window.mapping[0] || window.bytes < base(count) ||
            !grant.mapping[1] || grant.bytes != count * area)
            return false;
        routes_ = static_cast<Route*>(calloc(count, sizeof(Route)));
        fds_ = static_cast<pollfd*>(calloc(count + 3, sizeof(pollfd)));
        if (!routes_ || !fds_)
            return false;
        fds_[0] = {4, POLLIN, 0};
        fds_[1] = {grant.descriptors[0], POLLIN, 0};
        printf("hda: input=%u output=%u codecs=%#lx\n", inputs(caps), outputs(caps), info.sequence);
        regs_ = reinterpret_cast<volatile const uint8_t*>(window.mapping[0]);
        pcm_ = reinterpret_cast<uint8_t*>(grant.mapping[1]);
        fds_[2] = {-1, 0, 0};
        auto publish = [&](unsigned index, uint16_t wire, const char* name, DisplayPin pin) {
            auto& route = *new (&routes_[count_]) Route{};
            route.index = index;
            route.pin = pin;
            auto& f = fds_[3 + count_++];
            if (pin.support) {
                display_ = true;
                f = {-1, 0, 0};
                return true;
            }
            const auto dir = index < inputs(caps) ? TU_AUDIO_CAPTURE : TU_AUDIO_PLAYBACK;
            if (!route.stream.configure(mixer_, index, wire, dir, regs_, pcm_, pin, name))
                return false;
            f = {route.stream.link.control, POLLIN, 0};
            return true;
        };
        Allocation free{caps};
        for (unsigned i = 0; i < 15; ++i)
            if ((info.sequence & (1u << i)) && !Codec(*this, i).enumerate(free, publish))
                return false;
        if (!count_)
            printf("hda: no usable PCM path\n");
        if (display_) {
            pthread_t thread;
            if (tunix_channel_pair(updates_, O_CLOEXEC) ||
                pthread_create(&thread, nullptr, monitor, this))
                return false;
            fds_[2] = {updates_[1], POLLIN, 0};
        }
        return true;
    }

    bool run() {
        tunix_sched_set_latency(TU_LATENCY_INTERACTIVE, 0);
        for (;;) {
            WaitSet wait;
            auto& irq = fds_[1];
            if (irq.revents) {
                tunix_device_request reply;
                if (irq.revents != POLLIN || !operation(irq.fd, TUNIX_DEVICE_REARM_PENDING, reply))
                    return false;
            }
            if (fds_[2].revents && !update())
                return false;
            uint64_t deadline = UINT64_MAX;
            for (unsigned i = 0; i < count_; ++i) {
                if (fds_[i + 3].fd < 0)
                    continue;
                if (fds_[i + 3].revents)
                    return true;
                if (!routes_[i].stream.process(wait, deadline))
                    return false;
            }
            if (wait.wait(fds_, count_ + 3, deadline) < 0 && errno != EINTR)
                return false;
            if (fds_[0].revents)
                return true;
        }
    }
};
} // namespace
} // namespace sound::hda

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "hda-drv"))
        return 0;
    if (argc != 3 || strcmp(argv[1], "--service-device") ||
        tunix_service_role() != TU_ROLE_AUDIO_DRIVER)
        return 77;
    sound::hda::Controller driver;
    if (!driver.setup() || write(5, "\1", 1) != 1) {
        dprintf(2, "hda: startup failed errno=%d\n", errno);
        return 1;
    }
    close(5);
    const bool success = driver.run();
    if (!success)
        dprintf(2, "hda: stream error errno=%d\n", errno);
    _exit(success ? 0 : 1);
}
