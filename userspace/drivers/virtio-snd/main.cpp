// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "transfers.hpp"
#include "../../services/build_version.hpp"
#include <tunix/device_regions.h>
#include <tunix/audio_device.h>
#include <tunix/service.h>
#include <new>
#include <sched.h>
#include <stdio.h>
#include <sys/ioctl.h>

namespace sound {
namespace {
bool operation(int fd, unsigned op, tunix_device_request& r) {
    r = {};
    r.version = TUNIX_DEVICE_VERSION;
    r.size = sizeof(r);
    r.operation = op;
    return ioctl(fd, TUNIX_DEVICE_IOCTL, &r) == 0;
}

bool error(const char* phase) {
    dprintf(2, "virtio-snd: %s failed errno=%d\n", phase, errno);
    return false;
}

class Driver {
    int irq_ = -1;
    Ring queues_[wire::queue_count];
    Transfers playback_, recording_;
    Stream* streams_{};
    unsigned count_{}, rotation_{};
    int mixer_ = -1;
    pollfd* fds_{};
    bool irq_pending_{};

    bool rearm() {
        if (!irq_pending_)
            return true;
        tunix_device_request request;
        irq_pending_ = false;
        return operation(irq_, TUNIX_DEVICE_REARM_PENDING, request);
    }

    // A single outstanding command. Only this owner consumes IRQ and used
    // rings. Failure after publication is terminal, never repost the command.
    template <class T>
    uint32_t command(const T& request, void* reply = nullptr, unsigned size = 0) {
        auto& q = queues_[wire::control];
        if (size > wire::page - sizeof(T) - 4)
            return bad_message;
        memcpy(q.payload, &request, sizeof(T));
        memset(q.payload + sizeof(T), 0, size + 4);
        q.pair(0, 0, sizeof(T), size + 4);
        q.kick();
        const auto deadline = tunix::audio::now() + 2000000000;
        for (;;) {
            uint32_t id, bytes;
            const auto ready = q.pop(id, bytes);
            if (ready < 0)
                return 0;
            if (ready) {
                if (id || bytes < 4 || bytes > size + 4)
                    return 0;
                uint32_t result;
                memcpy(&result, q.payload + sizeof(T), 4);
                if (result == success && size) {
                    if (bytes != size + 4)
                        return 0;
                    memcpy(reply, q.payload + sizeof(T) + 4, size);
                }
                return result;
            }
            if (!rearm())
                return 0;
            const auto now = tunix::audio::now();
            if (now >= deadline)
                return 0;
            pollfd p{irq_, POLLIN, 0};
            const int n = poll(&p, 1, int((deadline - now + 999999) / 1000000));
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 || (n && p.revents != POLLIN))
                return 0;
            irq_pending_ = n;
        }
    }

    bool prepare_stream(Stream& s) {
        if (!s.prepared && command(Command{prepare, s.id}) != success)
            return false;
        s.prepared = true;
        return true;
    }

    bool release_stream(Stream& s) {
        if (s.playing && command(Command{stop, s.id}) != success)
            return error("PCM_STOP");
        // VirtIO 5.14.6.6.5 requires RELEASE to return every outstanding
        // data descriptor before the control completion. Never reuse buffers
        // after an ambiguous command result. Grant teardown still resets the
        // device, including on SIGKILL and every unsuccessful exit.
        if (s.prepared && command(Command{release, s.id}) != success)
            return error("PCM_RELEASE");
        s.playing = s.prepared = false;
        return true;
    }

    bool shutdown() {
        for (unsigned i = 0; i < count_; ++i)
            if (!release_stream(streams_[i]))
                return false;
        return true;
    }

    bool service_events() {
        auto& q = queues_[wire::events];
        bool dirty = false;
        for (;;) {
            uint32_t id, bytes;
            const int r = q.pop(id, bytes);
            if (r < 0)
                return false;
            if (!r)
                break;
            if (bytes != wire::event_bytes)
                return false;
            Command event;
            memcpy(&event, q.payload + id * wire::event_bytes, sizeof(event));
            if (event.op == pcm_xrun)
                for (unsigned i = 0; i < count_; ++i)
                    if (streams_[i].id == event.stream)
                        ++streams_[i].xruns;
            q.receive_event(id);
            dirty = true;
        }
        if (dirty)
            q.kick();
        return true;
    }

    bool describe(uint32_t count) {
        streams_ = static_cast<Stream*>(calloc(count, sizeof(Stream)));
        fds_ = static_cast<pollfd*>(calloc(size_t(count) + 2, sizeof(pollfd)));
        if (!streams_ || !fds_)
            return false;
        fds_[0] = {4, POLLIN, 0};
        fds_[1] = {irq_, POLLIN, 0};
        for (uint32_t i = 0; i < count; ++i) {
            Info info{};
            if (command(Query{pcm_info, i, 1, sizeof(Info)}, &info, sizeof(info)) != success)
                return error("PCM_INFO");
            Parameters params{};
            tunix_audio_config config{};
            if (!negotiate(info, i, config, params,
                           queues_[info.input ? wire::rx : wire::tx].depth / 2))
                continue;
            const auto result = command(params);
            if (result == unsupported)
                continue;
            if (result != success)
                return error("PCM_SET_PARAMS");
            snprintf(config.name, sizeof(config.name), "VirtIO Sound %s %u",
                     info.input ? "input" : "output", i);
            auto& s = *new (&streams_[count_]) Stream{};
            s.config = config;
            s.id = i;
            if (const auto e = s.publish(mixer_)) {
                errno = e;
                return error("endpoint publication");
            }
            fds_[count_ + 2] = {s.link.control, POLLIN, 0};
            ++count_;
            printf("virtio-snd: %s rate=%u channels=%u period=%u frames\n", config.name,
                   config.format.rate, config.format.channels, config.period);
        }
        return count_ != 0;
    }

public:
    bool setup() {
        mixer_ = tunix_service_scope(TU_AUDIO_DRIVER_SCOPE);
        if (mixer_ < 0 || close(3) || tunix_cap_enter())
            return false;
        tunix_device_request grant, active, info, notify;
        if (!operation(0, TUNIX_DEVICE_PREPARE, grant) ||
            !operation(0, TUNIX_DEVICE_ACTIVATE, active) ||
            !operation(0, TUNIX_DEVICE_AUDIO_INFO, info) ||
            !operation(0, TUNIX_DEVICE_REGION_INFO, notify))
            return error("device grant");
        irq_ = grant.descriptors[0];
        wire::Layout layout{};
        if (!notify.mapping[0] || !(notify.flags & 1) || !grant.mapping[1] ||
            !layout.build(info.argument, info.sequence, notify.bytes) ||
            layout.bytes != grant.bytes || !info.bytes || info.bytes > UINT32_MAX - 2)
            return error("queue geometry");
        auto* dma = reinterpret_cast<uint8_t*>(grant.mapping[1]);
        for (unsigned i = 0; i < wire::queue_count; ++i)
            queues_[i].init(i, layout.queues[i], dma, grant.argument, notify.mapping[0]);
        if (!playback_.init(queues_[wire::tx]) || !recording_.init(queues_[wire::rx]) ||
            !operation(0, TUNIX_DEVICE_START_IO, active))
            return error("start I/O");
        auto& events = queues_[wire::events];
        for (unsigned i = 0; i < events.depth; ++i)
            events.receive_event(i);
        events.kick();
        printf("virtio-snd: queues=%u/%u/%u/%u streams=%lu jacks=%lu maps=%lu\n", queues_[0].depth,
               queues_[1].depth, queues_[2].depth, queues_[3].depth, info.bytes, info.mapping[0],
               info.mapping[1]);
        return describe(info.bytes);
    }

    bool run() {
        tunix_sched_set_latency(TU_LATENCY_INTERACTIVE, 0);
        for (;;) {
            if (!service_events() || !playback_.collect() || !recording_.collect())
                return error("completion");
            tunix::audio::driver::WaitSet wait;
            uint64_t deadline = UINT64_MAX;
            for (unsigned n = 0; n < count_; ++n) {
                auto& s = streams_[(n + rotation_) % count_];
                if (s.scan())
                    return error("mixer queue");
                const auto& c = s.config;
                auto& pool = s.output() ? playback_ : recording_;
                const bool active = s.requested();
                const bool drain = s.output() && s.link.queue.available() > s.pending * c.period;
                if (active || drain) {
                    if (!prepare_stream(s))
                        return error("PCM_PREPARE");
                    // RX preposts enough work for 15ms of IRQ jitter without
                    // monopolizing the shared RX ring for one endpoint.
                    const unsigned lead = s.output() ? c.capacity / c.period
                                                     : 1 + (c.format.rate * 15u / 1000u) / c.period;
                    while (pool.room() && s.pending < lead && (s.output() || active) &&
                           pool.post(s)) {
                    }
                }
                if (!s.playing && s.pending) {
                    pool.notify();
                    if (command(Command{start, s.id}) != success)
                        return error("PCM_START");
                    s.playing = true;
                }
                if (active || s.pending)
                    s.idle_after = 0;
                if (s.output() && s.playing && !active && !s.pending) {
                    // A TX completion returns the descriptor. The backend may
                    // still have a full buffer in its mixer/FIFO. Keep the
                    // device running for two buffer durations without pinning
                    // the client or stalling another stream's completions.
                    const auto now = tunix::audio::now();
                    if (!s.idle_after)
                        s.idle_after = now + 2000000000ull * c.capacity / c.format.rate;
                    if (now < s.idle_after) {
                        if (s.idle_after < deadline)
                            deadline = s.idle_after;
                        wait.include(s);
                        continue;
                    }
                }
                if (s.playing && !active && !s.pending && !release_stream(s))
                    return false;
                if (s.pending) {
                    if (s.deadline <= tunix::audio::now())
                        return error("device completion deadline");
                    if (s.deadline < deadline)
                        deadline = s.deadline;
                }
                // Saturated queues need only a hardware completion. The
                // producer never waits for an interrupt on an empty ring.
                if (!s.pending ||
                    (active && s.output() && pool.room() && s.pending < c.capacity / c.period))
                    wait.include(s);
            }
            rotation_ = (rotation_ + 1) % count_;
            playback_.notify();
            recording_.notify();
            if (!rearm())
                return error("rearm");
            const auto n = wait.wait(fds_, count_ + 2, deadline);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                return error("wait for IRQ or mixer");
            }
            if (fds_[1].revents && fds_[1].revents != POLLIN)
                return error("IRQ retired");
            irq_pending_ = fds_[1].revents;
            if (fds_[0].revents)
                return shutdown();
            for (unsigned i = 0; i < count_; ++i)
                if (fds_[i + 2].revents)
                    return shutdown();
        }
    }
};
}
}

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "virtio-snd-drv"))
        return 0;
    if (argc != 3 || strcmp(argv[1], "--service-device") ||
        tunix_service_role() != TU_ROLE_AUDIO_DRIVER)
        return 77;
    sound::Driver driver;
    if (!driver.setup() || write(5, "\1", 1) != 1)
        return 1;
    close(5);
    // Grant teardown owns interrupt masking, reset, DMA and IOTLB retirement,
    // including every command still in flight after an uncertain completion.
    _exit(driver.run() ? 0 : 1);
}
