// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "pcm.hpp"
#include "timing.hpp"
#include "../shared_event.hpp"
#include <tunix/driver/audio_link.hpp>
#include <pthread.h>
#include <stdlib.h>

namespace tunix::audio {

/// One application edge. All mutable DSP state belongs to a single clock worker.
struct Stream {
    Link link;
    Converter converter;
    tunix_audio_format format{};
    uint32_t direction{};
    uint64_t command{}, xruns{}, gaps{};
    uint32_t poll_token{};
    ClockServo servo{};
    bool async{}, running{}, failed{}, xrun{}, draining{};

    void notify_poll();
    void fail(int error);
    bool inspect();
    void process(Span bus, uint64_t time, uint32_t latency, uint32_t rate);
};

struct Plan {
    Stream** streams{};
    unsigned count{}, capacity{};

    ~Plan() {
        free(streams);
    }

    bool reserve(unsigned n);
};

/** One transport per independent clock, one producer of the mix. Control
 * publishes a replacement plan only between edits. The worker owns no graph
 * references beyond one pass, including its interruptible wait.
 */
class Engine {
    Plan plans_[2]{};
    Plan *published_ = plans_, *reader_{};
    pthread_t thread_{};
    bool started_{}, stop_{};
    tunix::service::EventState* changed_{};
    float* mix_{};
    tunix_audio_format mix_format_{};
    uint32_t period_{};
    Link* hardware_{};
    Lead lead_;
    Converter device_converter_;
    uint32_t gain_ = TU_AUDIO_UNITY;
    bool muted_{}, seeking_{};
    void run_device(bool start);
    uint64_t next_{}, carry_{}, failure_{}, run_started_{};
    tunix_audio_metrics stats_{};

    static void* work(void* self);
    void cycle(Plan& plan, uint64_t generation);
    int render(Plan& plan, uint64_t begin, uint32_t delay);
    Plan& alternate();
    void publish(Plan& plan);

public:
    Engine() = default;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    ~Engine();
    int prepare(const tunix_audio_device& d, Link* hardware);
    int attach(Stream& stream);
    void detach(Stream& stream);

    unsigned count() const {
        return published_->count;
    }

    void volume(uint32_t gain, bool mute) {
        release(gain_, gain);
        release(muted_, mute);
    }

    tunix_audio_metrics metrics() const;
    void stop();
};

inline uint64_t frames_for(uint64_t frames, uint32_t from, uint32_t to) {
    return (frames * to + from - 1) / from;
}
} // namespace tunix::audio
