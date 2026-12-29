// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/driver/audio_link.hpp>

namespace tunix::audio::driver {
/** A negotiated hardware stream. DMA is never shared with arbitrary clients.
 * The driver observes a new playback credit only after its DMA period retires.
 * Input publishes completed periods only while requested. Stop drains playback
 * and discards pending capture so a new owner cannot inherit microphone data.
 */
struct Port {
    Link link;
    tunix_audio_config config{};
    tunix_audio_endpoint endpoint{};
    uint64_t frames{}, xruns{}, gaps{};

    int publish(int directory) {
        if (directory < 0)
            return EBADF;
        tunix_audio_reply reply{};
        const int e =
            request(link, {TU_AUDIO_PROTOCOL, TU_AUDIO_EXPORT, config, 0}, reply, directory);
        if (!e)
            endpoint = reply.device.endpoint;
        return e;
    }

    bool output() const {
        return config.direction == TU_AUDIO_PLAYBACK;
    }

    uint64_t run{};

    bool requested() const {
        return (run & mask) == Command::start;
    }

    size_t period_bytes() const {
        return size_t(config.period) * frame_bytes(config.format);
    }

    int scan() {
        auto& q = link.queue;
        if (const auto e = q.scan())
            return e;
        const auto request = acquire(q.peer->command);
        if (request != run) {
            if (request < run || (request & mask) > Command::start)
                return EPROTO;
            run = request;
            release(q.own->boundary, q.position());
            release(q.own->command, run);
            return q.event.publish();
        }
        return 0;
    }

    bool fetch(void* target, uint32_t offset) {
        const auto span = link.queue.span(offset);
        if (span.count < config.period)
            return false;
        memcpy(target, span.data, period_bytes());
        return true;
    }

    /// Call with a completed DMA period. A stopped or backpressured input
    /// cannot hold the hardware ring or block other streams on this device.
    bool complete(const void* source, uint32_t device_delay, uint64_t submitted_run) {
        auto& q = link.queue;
        frames += config.period;
        if (!output()) {
            if (!requested() || submitted_run != run || acquire(q.peer->command) != run)
                return true;
            const auto span = q.span();
            if (span.count < config.period) {
                ++xruns;
                return true;
            }
            memcpy(span.data, source, period_bytes());
        }
        if (q.advance(config.period))
            return false;
        q.report(frames, now(), xruns, gaps, device_delay);
        return !q.event.publish();
    }
};

/** Combine device IRQs and supervisor stop with independently owned mixer
 * predicates. Capture each predicate (Port::scan) before inspecting its queue.
 * Over the wait-vector width, a deadline covers omitted predicates. This
 * affects idle latency only, never the number of endpoints one driver exports.
 */
class WaitSet {
    tunix::service::DirectionalEvent* sources_[TUNIX_EVENT_VECTOR_MAX_WORDS];
    tunix_event_spec predicates_[TUNIX_EVENT_VECTOR_MAX_WORDS];
    unsigned count_{};
    bool overflow_{};

public:
    void include(Port& p) {
        if (count_ == TUNIX_EVENT_VECTOR_MAX_WORDS) {
            overflow_ = true;
            return;
        }
        auto& event = p.link.queue.event;
        predicates_[count_] = event.predicate();
        sources_[count_++] = &event;
    }

    int wait(pollfd* fds, unsigned n, uint64_t deadline = UINT64_MAX) {
        if (overflow_) {
            const auto fallback = now() + 1000000;
            if (fallback < deadline)
                deadline = fallback;
        }
        if (!count_) {
            const auto t = now();
            const auto ms = deadline == UINT64_MAX ? -1
                            : deadline <= t        ? 0
                                                   : int((deadline - t + 999999) / 1000000);
            return poll(fds, n, ms);
        }
        for (unsigned i = 0; i < count_; ++i) {
            if (auto e = sources_[i]->arm()) {
                while (i)
                    sources_[--i]->disarm();
                errno = e;
                return -1;
            }
        }
        uint64_t bits[(TUNIX_EVENT_VECTOR_MAX_WORDS + 63) / 64]{};
        tunix_event_wait_vector wait{3,      sizeof(wait),   uintptr_t(predicates_),
                                     count_, uintptr_t(fds), n,
                                     0,      deadline,       uintptr_t(bits)};
        int result = tunix_wait_events_vector(&wait);
        for (unsigned i = 0; i < count_; ++i)
            sources_[i]->disarm();
        return result;
    }
};
} // namespace tunix::audio::driver
