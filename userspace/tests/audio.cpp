// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../tools/audioctl.hpp"
#include <tunix/audio_control.h>
#include <tunix/driver/audio_link.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <pthread.h>

using namespace tunix::audio;

namespace {
struct Handle {
    tunix_audio_stream* s{};

    ~Handle() {
        tunix_audio_close(s);
    }
};

struct Load {
    bool stop{};
    pthread_t* threads{};
    unsigned count{};

    ~Load() {
        release(stop, true);
        for (unsigned i = 0; i < count; ++i)
            pthread_join(threads[i], nullptr);
        free(threads);
    }

    static void* compute(void* data) {
        auto& x = *static_cast<Load*>(data);
        uint64_t value = 1;
        while (!acquire(x.stop)) {
            for (int i = 0; i < 1000; ++i)
                value = value * 6364136223846793005ull + 1;
            asm volatile("" : "+r"(value));
        }
        return nullptr;
    }

    bool saturate() {
        const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        if (cpus <= 0 || cpus > UINT32_MAX / 2)
            return false;
        threads = static_cast<pthread_t*>(calloc(cpus * 2, sizeof(*threads)));
        if (!threads)
            return false;
        while (count < 2 * cpus) {
            const auto e = pthread_create(&threads[count], nullptr, compute, this);
            if (e) {
                errno = e;
                return false;
            }
            ++count;
        }
        printf("audio: %u competing CPU workers on %ld CPUs\n", count, cpus);
        return true;
    }
};

/// Detach hardware with submitted DMA. The replacement may serve new
/// clients, but an old stream and its endpoint identity must stay retired.
int unplug() {
    Handle old;
    tunix_audio_config c{{},          {48000, 2, TU_AUDIO_S16, 3}, TU_AUDIO_PLAYBACK, 240, 960, 0,
                         "Retirement"};
    const int events = tunix_audio_watch();
    if (events < 0 || tunix_audio_open(&c, &old.s))
        return audio_error("initial route");
    const auto deadline = now() + 8000000000;
    uint64_t frames = 0;
    while (!tunix_audio_wait(old.s, 1, deadline)) {
        uint32_t count = c.period;
        void* data{};
        if (tunix_audio_begin(old.s, &data, &count))
            break;
        memset(data, 0, 4 * count);
        if (tunix_audio_commit(old.s, count) || (!frames && tunix_audio_start(old.s)))
            break;
        const auto before = frames;
        frames += count;
        if (before < 4800 && frames >= 4800)
            dprintf(1, "audio: unplug active interface\n");
    }
    if (frames < 4800 || (errno != ENODEV && errno != EPIPE))
        return audio_error("unplug notification");
    dprintf(1, "audio: waiting for replacement\n");
    tunix_audio_device device{};
    while (tunix_audio_get_device({}, TU_AUDIO_PLAYBACK, &device)) {
        pollfd p{events, POLLIN, 0};
        if (errno != ENODEV || now() >= deadline || poll(&p, 1, 2000) != 1 ||
            tunix_audio_changed(events) < 0)
            return audio_error("replacement notification");
    }
    close(events);
    tunix_audio_status s{};
    if (device.endpoint.provider != c.endpoint.provider || device.endpoint.id == c.endpoint.id ||
        !tunix_audio_get_device(c.endpoint, TU_AUDIO_PLAYBACK, &device) ||
        !tunix_audio_query(old.s, &s))
        return audio_error("old route resurrected");
    return 0;
}

// Bring a device online, then leave a full, stopped queue while PID 1
// retires the service. A blocked native wait must complete even when no
// process remains to increment the cursor. Earlier audio is all silence.
int recovery(bool driver_loss) {
    Handle old;
    tunix_audio_config config{
        {}, {48000, 2, TU_AUDIO_S16, 3}, TU_AUDIO_PLAYBACK, 240, 960, 0, "Old stream"};
    if (tunix_audio_open(&config, &old.s))
        return audio_error("prepare recovery");
    auto prime = [&] {
        void* samples;
        auto count = config.capacity;
        if (tunix_audio_begin(old.s, &samples, &count))
            return false;
        memset(samples, 0, count * 4);
        return !tunix_audio_commit(old.s, count);
    };
    if (!prime() || tunix_audio_start(old.s) || tunix_audio_wait(old.s, 1, now() + 2000000000) ||
        tunix_audio_pause(old.s) || !prime() || send(3, "R", 1, MSG_NOSIGNAL) != 1)
        return audio_error("activate old stream");
    if (!tunix_audio_wait(old.s, 1, now() + 5000000000) ||
        (errno != EPIPE && !(driver_loss && errno == ENODEV)))
        return audio_error("lost provider did not wake client");
    char confirm;
    if (recv(3, &confirm, 1, 0) != 1 || confirm != 'R')
        return audio_error("provider replacement");
    close(3);
    tunix_audio_device next{};
    if (tunix_audio_get_device({}, TU_AUDIO_PLAYBACK, &next) ||
        (driver_loss ? (next.endpoint.provider != config.endpoint.provider ||
                        next.endpoint.id == config.endpoint.id)
                     : next.endpoint.provider == config.endpoint.provider) ||
        !tunix_audio_get_device(config.endpoint, TU_AUDIO_PLAYBACK, &next) ||
        errno != (driver_loss ? ENODEV : ESTALE))
        return audio_error("old endpoint survived restart");
    next.endpoint.provider = 0;
    if (!tunix_audio_get_device(next.endpoint, TU_AUDIO_PLAYBACK, &next) || errno != EINVAL)
        return audio_error("bare endpoint ID accepted");
    puts("audio: provider loss woke parked writer and stale generation was rejected");
    return 0;
}

// Cross the driver's idle timeout in both directions. All bursts must
// run on the same endpoint. A final ramp verifies that the reopened
// interface delivers samples rather than just acknowledging the command.
int reopen() {
    tunix_audio_device d{};
    if (tunix_audio_get_device({}, TU_AUDIO_PLAYBACK, &d))
        return audio_error("lookup output");
    for (unsigned pass = 0; pass < 12; ++pass) {
        {
            Handle active;
            tunix_audio_config config{
                d.endpoint, {48000, 2, TU_AUDIO_S16, 3}, TU_AUDIO_PLAYBACK, 0, 0,
                0,          "Repeated short stream"};
            if (tunix_audio_open(&config, &active.s))
                return audio_error("reopen output");
            uint32_t count = config.capacity;
            void* samples;
            if (tunix_audio_begin(active.s, &samples, &count))
                return audio_error("prime short stream");
            memset(samples, 0, size_t(count) * 4);
            if (tunix_audio_commit(active.s, count) || tunix_audio_start(active.s) ||
                tunix_audio_drain(active.s, now() + 2000000000))
                return audio_error("drain short stream");
        }
        const auto delay = uint64_t(d.capacity) * 1000000000 / d.format.rate;
        const auto ns = delay * (pass % 4);
        timespec t{time_t(ns / 1000000000), long(ns % 1000000000)};
        nanosleep(&t, nullptr);
    }
    return 0;
}

// Two independent device clocks. Switching the default must affect new
// connections only, even while both exported streams are in flight.
int routes() {
    tunix_audio_endpoint cursor{};
    tunix_audio_device item{}, bus[2]{};
    unsigned n = 0;
    while (!tunix_audio_next(&cursor, &item)) {
        if (item.direction == TU_AUDIO_PLAYBACK && n < 2)
            bus[n++] = item;
    }
    if (errno != ENOENT || n != 2 || bus[0].endpoint.id == bus[1].endpoint.id)
        return audio_error("enumerate routes");
    printf("audio: first device %s, second device %s\n", bus[0].name, bus[1].name);
    Handle live[2];
    constexpr unsigned total = 48000;
    const auto deadline = now() + 5000000000;
    for (unsigned i = 0; i < 2; ++i) {
        tunix_audio_config config{{}, {48000, 2, TU_AUDIO_S16, 3}, TU_AUDIO_PLAYBACK, 240, total,
                                  0,  "Independent route"};
        if (tunix_audio_set(bus[i].endpoint, TU_AUDIO_PLAYBACK, TU_AUDIO_DEFAULT_ROUTE, 0) ||
            tunix_audio_open(&config, &live[i].s) || config.endpoint.id != bus[i].endpoint.id)
            return audio_error("select output");
        uint32_t frames = total;
        void* data;
        if (tunix_audio_begin(live[i].s, &data, &frames) || frames != total)
            return audio_error("prime output");
        auto* p = static_cast<int16_t*>(data);
        for (unsigned j = 0; j < frames; ++j) {
            const auto value = (int(j % 4093) - 2046) * int(i + 1);
            p[2 * j] = value;
            p[2 * j + 1] = -value;
        }
        if (tunix_audio_commit(live[i].s, frames) || tunix_audio_start(live[i].s))
            return audio_error("activate route");
    }
    for (auto& h : live) {
        tunix_audio_status status{};
        if (tunix_audio_wait(h.s, total / 4, deadline) || tunix_audio_query(h.s, &status) ||
            status.position < total / 4 || status.position >= total)
            return audio_error("independent progress");
    }
    for (auto& h : live)
        if (tunix_audio_drain(h.s, deadline))
            return audio_error("finish route");
    timespec tail{0, 200000000};
    nanosleep(&tail, nullptr);
    return 0;
}

// Go beyond the wait vector. Only the final two producers run, so a mixer
// which only services streams that fit the vector will never make progress.
// Read from the login-local bus and verify exact addition in both channels.
int mix() {
    constexpr unsigned idle = TUNIX_EVENT_VECTOR_MAX_WORDS;
    Handle outputs[idle + 2], input;
    tunix_audio_config config{
        {0, TU_AUDIO_LOOPBACK}, {48000, 2, TU_AUDIO_S16, 3}, TU_AUDIO_PLAYBACK, 240, 960, 0,
        "Concurrent stream"};
    constexpr uint32_t duration = 24000;
    for (unsigned i = 0; i < idle + 2; ++i) {
        if (i >= idle)
            config.capacity = duration;
        auto& s = outputs[i].s;
        if (tunix_audio_open(&config, &s))
            return audio_error("grow mixer");
        if (i < idle)
            continue;
        void* data;
        uint32_t count = duration;
        if (tunix_audio_begin(s, &data, &count) || count != duration)
            return audio_error("prepare mix");
        const int16_t level = i == idle ? 7000 : 5000;
        auto* p = static_cast<int16_t*>(data);
        for (unsigned j = 0; j < count; ++j) {
            p[2 * j] = level;
            p[2 * j + 1] = -level;
        }
        if (tunix_audio_commit(s, count))
            return audio_error("publish mix");
    }
    config.direction = TU_AUDIO_CAPTURE;
    if (tunix_audio_open(&config, &input.s) || tunix_audio_start(outputs[idle].s) ||
        tunix_audio_start(outputs[idle + 1].s) || tunix_audio_start(input.s))
        return audio_error("start mix");
    const auto deadline = now() + 3000000000;
    // The two producer starts are independent. Skip any leading silence
    // or a single producer's first period until both starts take effect.
    uint32_t mixed = 0, remaining = duration;
    while (mixed < 4 * config.period && remaining) {
        void* data;
        uint32_t count = remaining;
        if (tunix_audio_wait(input.s, config.period, deadline) ||
            tunix_audio_begin(input.s, &data, &count))
            return audio_error("receive mix");
        const auto* p = static_cast<const int16_t*>(data);
        for (unsigned j = 0; j < count && mixed < 4 * config.period; ++j) {
            const auto sample = p[2 * j];
            if (p[2 * j + 1] != -sample)
                return audio_error("mix channel order");
            if (sample == 12000)
                ++mixed;
            else if (mixed || (sample && sample != 7000 && sample != 5000))
                return audio_error("mix sample");
        }
        if (tunix_audio_commit(input.s, count))
            return audio_error("release mix");
        remaining -= count;
    }
    if (mixed != 4 * config.period)
        return audio_error("missing contributors");
    printf("audio: %u simultaneous streams, %u exact mixed stereo frames\n", idle + 3, mixed);
    return 0;
}

int test(bool hardware, bool duplex, bool stress) {
    Handle input, output;
    tunix_audio_config config{{0, hardware ? 0 : TU_AUDIO_LOOPBACK},
                              {48000, 2, TU_AUDIO_S16, 3},
                              TU_AUDIO_PLAYBACK,
                              240,
                              1927,
                              0,
                              "PCM qualification"};
    if (tunix_audio_open(&config, &output.s))
        return audio_error("open playback");
    // A loopback recording observes the post-mix bus, never the microphone.
    auto capture = config;
    capture.direction = TU_AUDIO_CAPTURE;
    capture.capacity = 2 * config.capacity;
    if (duplex)
        capture.endpoint = {};
    if ((!hardware || duplex) && tunix_audio_open(&capture, &input.s))
        return audio_error("open capture");
    if (tunix_audio_volume(output.s, 500000))
        return audio_error("stream volume");

    uint32_t frames = 32;
    void* data{};
    if (tunix_audio_begin(output.s, &data, &frames))
        return audio_error("first loan");
    if (!hardware) {
        const int child = fork();
        if (child < 0)
            return audio_error("fork");
        if (!child) {
            unsigned char resident = 0;
            _exit(mincore(data, page, &resident) == -1 && errno == ENOMEM ? 0 : 2);
        }
        int status{};
        if (waitpid(child, &status, 0) != child || status)
            return audio_error("fork mapping unexpectedly accessible");
    }
    if (!tunix_audio_commit(output.s, frames + 1) || errno != EINVAL ||
        tunix_audio_commit(output.s, 0) || tunix_audio_flush(output.s))
        return audio_error("loan/flush");

    Load load;
    if (stress && !load.saturate())
        return audio_error("load");
    unsigned consumed = 0, found = 0, checked = 0;
    const auto deadline = now() + 15000000000;
    const uint32_t total = stress ? 240000 : hardware ? 48000 : 24000;
    bool running = false;
    while (consumed < total || (input.s && checked < total)) {
        if (consumed < total) {
            if (tunix_audio_wait(output.s, config.period, deadline))
                return audio_error("wait for playback space");
            frames = total - consumed;
            if (tunix_audio_begin(output.s, &data, &frames))
                return audio_error("borrow playback");
            auto* p = static_cast<int16_t*>(data);
            for (unsigned i = 0; i < frames; ++i) {
                // Signed diagnostic ramp with an inverse right channel.
                int16_t sample = int16_t(2 * (int((consumed + i) % 4093) - 2046));
                p[2 * i] = sample;
                p[2 * i + 1] = -sample;
            }
            consumed += frames;
            if (tunix_audio_commit(output.s, frames))
                return audio_error("publish playback");
            if (!running) {
                if ((input.s && tunix_audio_start(input.s)) || tunix_audio_start(output.s))
                    return audio_error("start");
                running = true;
            }
        }
        if (consumed == total && running) {
            if (tunix_audio_drain(output.s, deadline))
                return audio_error("drain");
            running = false;
        }
        if (input.s) {
            if (consumed == total && tunix_audio_wait(input.s, 1, deadline))
                return audio_error("wait for final capture frames");
            while (true) {
                frames = UINT32_MAX;
                if (tunix_audio_begin(input.s, &data, &frames)) {
                    if (errno == EAGAIN)
                        break;
                    return audio_error("borrow capture");
                }
                auto* samples = static_cast<const int16_t*>(data);
                for (unsigned i = 0; i < frames; ++i) {
                    if (duplex) {
                        if (samples[2 * i] || samples[2 * i + 1])
                            return audio_error("unexpected nonzero null recording");
                        ++checked;
                        continue;
                    }
                    if (samples[2 * i] != -samples[2 * i + 1] || abs(samples[2 * i]) > 2046)
                        return audio_error("stereo gain mismatch");
                    if ((!checked && samples[2 * i] == 0) || checked == total)
                        continue;
                    if (samples[2 * i] != int(checked % 4093) - 2046)
                        return audio_error("out of order or missing loopback sample");
                    ++checked;
                    found += samples[2 * i] != 0;
                }
                if (tunix_audio_commit(input.s, frames))
                    return audio_error("release capture");
            }
        }
    }
    if ((input.s && tunix_audio_pause(input.s)) || tunix_audio_pause(output.s))
        return audio_error("drain");
    tunix_audio_status status{};
    if (tunix_audio_query(output.s, &status) || status.position != total ||
        status.available != config.capacity || !status.timestamp_ns ||
        (!hardware && found < total / 2))
        return audio_error("invalid playback position or missing capture data");
    printf("audio: playback=%u loopback_nonzero=%u status_xruns=%lu\n", total, found, status.xruns);
    if (duplex) {
        if (tunix_audio_flush(input.s) || tunix_audio_start(input.s) ||
            tunix_audio_wait(input.s, 1, deadline) || tunix_audio_pause(input.s))
            return audio_error("restart capture");
        printf("audio: null recording=%u, capture restart passed\n", checked);
        if (audio_stats(capture.endpoint, TU_AUDIO_CAPTURE))
            return 1;
    }
    if (hardware) {
        const timespec tail{0, 200000000};
        nanosleep(&tail, nullptr);
    }
    return audio_stats(config.endpoint, TU_AUDIO_PLAYBACK);
}
}

int audio_qualify(const char* method) {
    if (!strcmp(method, "routes"))
        return routes();
    if (!strcmp(method, "reopen"))
        return reopen() || test(true, false, false);
    if (!strcmp(method, "unplug"))
        return unplug() || test(true, false, false);
    if (!strcmp(method, "loopback"))
        return test(false, false, false) || mix();
    if (!strcmp(method, "recovery"))
        return recovery(false) || test(true, false, false);
    if (!strcmp(method, "driver-loss"))
        return recovery(true) || test(true, false, false);
    if (!strcmp(method, "hardware"))
        return test(true, false, false);
    if (!strcmp(method, "stress"))
        return test(true, false, true);
    if (!strcmp(method, "duplex"))
        return test(true, true, false);
    return 2;
}
