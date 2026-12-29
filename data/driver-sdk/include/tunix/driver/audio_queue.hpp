// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/audio_protocol.h>
#include <tunix/driver/directional_event.hpp>

namespace tunix::audio {
constexpr uint32_t page = 4096;

constexpr uint32_t sample_bytes(uint32_t encoding) {
    switch (encoding) {
    case TU_AUDIO_U8:
        return 1;
    case TU_AUDIO_S16:
        return 2;
    case TU_AUDIO_S24:
        return 3;
    case TU_AUDIO_S32:
    case TU_AUDIO_F32:
    case TU_AUDIO_S24_32:
        return 4;
    case TU_AUDIO_F64:
        return 8;
    default:
        return 0;
    }
}

constexpr uint32_t frame_bytes(tunix_audio_format f) {
    auto width = sample_bytes(f.encoding);
    if (!width || !f.rate || !f.channels || f.channels > UINT32_MAX / width ||
        (f.channel_mask && unsigned(__builtin_popcount(f.channel_mask)) != f.channels))
        return 0;
    return width * f.channels;
}

constexpr bool direction(uint32_t d) {
    return d == TU_AUDIO_PLAYBACK || d == TU_AUDIO_CAPTURE;
}

/** Immutable local geometry. Nothing in the mapped objects selects an address,
 * a sample size or an allocation. Return zero on unrepresentable geometry.
 */
constexpr size_t storage(uint32_t capacity, uint32_t stride) {
    if (!capacity || !stride || capacity > (SIZE_MAX - 2 * page + 1) / stride)
        return 0;
    return (page + size_t(capacity) * stride + page - 1) & ~size_t(page - 1);
}

template <typename T> inline T acquire(const T& value) {
    return __atomic_load_n(&value, __ATOMIC_ACQUIRE);
}

template <typename T> inline void release(T& value, T next) {
    __atomic_store_n(&value, next, __ATOMIC_RELEASE);
}

enum Command : uint64_t { pause = 0, start = 1, flush = 2, drain = 3, mask = 3 };

/** The client publishes a generation with each requested state. The engine
 * echoes it only at a period boundary, after applying the transition.
 */
struct alignas(64) Cursor {
    tunix::service::DirectionalState event;
    alignas(64) uint64_t position;
    uint64_t command;
    uint64_t boundary; ///< First capture frame submitted for this run.
    uint32_t gain;
    uint32_t error;
    uint32_t poll_minimum; ///< Client requests a poll notification above this threshold.
    uint32_t poll_token;   ///< Server sequence or client acknowledgement. One byte outstanding.
    alignas(64) uint64_t stamp;
    uint64_t clock_frames;
    uint64_t clock_ns;
    uint64_t xruns;
    uint64_t discontinuities;
    uint32_t delay;
    int32_t trim;
};

static_assert(sizeof(Cursor) == 256);

struct Span {
    uint8_t* data;
    uint32_t count;
};

/** Single logical owner on each side. Private absolute cursors bound the peer
 * advance even if a client changes a shared word during a cycle. No cached
 * peer address, length or index is used. Only PCM passes through the ring.
 */
class Queue {
    uint8_t* pcm_{};
    uint64_t local_{}, seen_{}, stamp_{};
    uint32_t capacity_{}, stride_{};
    bool producer_{};

public:
    Cursor* own{};
    const Cursor* peer{};
    tunix::service::DirectionalEvent event;

    void bind(void* producer, void* consumer, bool writing, uint32_t frames, uint32_t width) {
        own = static_cast<Cursor*>(writing ? producer : consumer);
        peer = static_cast<const Cursor*>(writing ? consumer : producer);
        pcm_ = static_cast<uint8_t*>(producer) + page;
        producer_ = writing;
        capacity_ = frames;
        stride_ = width;
        local_ = seen_ = stamp_ = 0;
        event.bind(&own->event, &peer->event);
    }

    bool writing() const {
        return producer_;
    }

    uint32_t capacity() const {
        return capacity_;
    }

    uint32_t stride() const {
        return stride_;
    }

    uint64_t position() const {
        return local_;
    }

    uint64_t observed() const {
        return seen_;
    }

    uint32_t available() const {
        return producer_ ? capacity_ - uint32_t(local_ - seen_) : uint32_t(seen_ - local_);
    }

    /// Capture the event before the cursor. Park only after arming this observation.
    int scan() {
        event.capture();
        if (const auto error = acquire(peer->error))
            return error <= INT32_MAX ? int(error) : EPROTO;
        const auto next = acquire(peer->position);
        // Credits never wrap. Validate ordering before subtracting, including
        // a consumer advertising UINT64_MAX before the first frame.
        if (next < seen_ || (producer_ ? next > local_ : next - local_ > capacity_))
            return EPROTO;
        seen_ = next;
        return 0;
    }

    /// Get one contiguous portion inside the last observed credit, without advancing.
    Span span(uint32_t offset = 0) const {
        if (offset >= available())
            return {};
        const auto index = uint32_t((local_ + offset) % capacity_);
        const auto left = available() - offset;
        return {pcm_ + size_t(index) * stride_,
                left < capacity_ - index ? left : capacity_ - index};
    }

    int advance(uint32_t count) {
        if (count > available())
            return EINVAL;
        if (count > UINT64_MAX - local_)
            return EOVERFLOW;
        local_ += count;
        release(own->position, local_);
        return 0;
    }

    /// One writer. Odd stamp while mutating. A delayed or hostile writer cannot
    /// stall a reader because a torn sample simply fails the observation.
    void report(uint64_t position, uint64_t ns, uint64_t xruns, uint64_t gaps, uint32_t delay,
                int32_t trim = 0) {
        __atomic_store_n(&own->stamp, ++stamp_, __ATOMIC_SEQ_CST);
        release(own->clock_frames, position);
        release(own->clock_ns, ns);
        release(own->xruns, xruns);
        release(own->discontinuities, gaps);
        release(own->delay, delay);
        release(own->trim, trim);
        release(own->stamp, ++stamp_);
    }

    /// Clock only. Control readers may sample this while the owner moves
    /// its private cursor. Keep the mapping alive throughout the observation.
    bool observe_clock(tunix_audio_status& status) const {
        const auto begin = acquire(peer->stamp);
        if (begin & 1)
            return false;
        status = {acquire(peer->clock_frames),
                  acquire(peer->clock_ns),
                  acquire(peer->xruns),
                  acquire(peer->discontinuities),
                  0,
                  acquire(peer->delay),
                  acquire(peer->trim),
                  0};
        return begin == acquire(peer->stamp);
    }

    bool observe(tunix_audio_status& status) const {
        if (!observe_clock(status))
            return false;
        status.available = available();
        return true;
    }
};
} // namespace tunix::audio
