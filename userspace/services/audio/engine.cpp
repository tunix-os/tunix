// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "engine.hpp"
#include <new>
#include <sched.h>

namespace tunix::audio {
namespace {
constexpr uint64_t second = 1000000000;

void add(uint64_t& field, uint64_t n = 1) {
    release(field, acquire(field) + n);
}

void peak(uint64_t& field, uint64_t n) {
    if (n > acquire(field))
        release(field, n);
}

// Transfer over at most two physical spans of an SPSC queue. Publish credit
// only after all reads/writes for this quantum, never per sample.
int transfer(Queue& q, Converter& converter, Span& bus, float gain, bool mix) {
    uint32_t moved = 0;
    while (bus.count) {
        auto ring = q.span(moved);
        const auto before = ring.count;
        if (q.writing())
            converter.run(bus, ring, gain, false);
        else
            converter.run(ring, bus, gain, mix);
        moved += before - ring.count;
        if (!before || ring.count)
            break;
    }
    return moved ? q.advance(moved) : 0;
}
}

// A poll consumer may leave the descriptor unread indefinitely. Keep at
// most one advisory byte in flight. PCM and authoritative cursors always
// stay in shared memory, including when the client also uses native waits.
void Stream::notify_poll() {
    auto& q = link.queue;
    const auto minimum = acquire(q.peer->poll_minimum);
    if (minimum && (failed || q.capacity() - q.available() >= minimum) &&
        acquire(q.peer->poll_token) == poll_token) {
        const char ready = 1;
        if (send(link.control, &ready, 1, MSG_DONTWAIT | MSG_NOSIGNAL) == 1)
            release(q.own->poll_token, ++poll_token);
    }
}

void Stream::fail(int error) {
    failed = true;
    running = false;
    release(link.queue.own->error, uint32_t(error));
    notify_poll();
    (void)link.queue.event.publish();
}

bool Stream::inspect() {
    if (failed)
        return false;
    auto& q = link.queue;
    if (auto e = q.scan()) {
        fail(e);
        return false;
    }
    const auto request = acquire(q.peer->command);
    if (request != command) {
        if (request < command || ((request & mask) == Command::drain && q.writing())) {
            fail(EPROTO);
            return false;
        }
        command = request;
        draining = (command & mask) == Command::drain;
        running = draining || (command & mask) == Command::start;
        if (draining) {
            if (auto e = q.scan()) {
                fail(e);
                return false;
            }
            return true;
        }
        if ((command & mask) == Command::flush) {
            converter.reset();
            servo = {};
            xrun = false;
            ++gaps;
            if (!q.writing()) {
                // The request's release covers the producer's final cursor.
                if (auto e = q.scan()) {
                    fail(e);
                    return false;
                }
                q.advance(q.available());
            }
            q.report(q.position(), now(), xruns, gaps, 0);
        }
        release(q.own->command, command);
        (void)q.event.publish();
    }
    notify_poll();
    return running;
}

void Stream::process(Span bus, uint64_t time, uint32_t latency, uint32_t rate) {
    auto& q = link.queue;
    const uint32_t gain = acquire(q.peer->gain);
    if (gain > TU_AUDIO_UNITY) {
        fail(EINVAL);
        return;
    }
    int32_t adjust = 0;
    if (async && !draining) {
        adjust = servo.update(q.available(), q.capacity(), bus.count, rate);
        converter.trim(adjust);
    }
    if (auto e = transfer(q, converter, bus, float(gain) / TU_AUDIO_UNITY, !q.writing())) {
        fail(e);
        return;
    }
    const bool complete =
        draining && !q.available() && converter.finish(bus, float(gain) / TU_AUDIO_UNITY);
    if (complete) {
        draining = running = xrun = false;
        converter.reset();
        servo = {};
    } else {
        if (bus.count && !xrun) {
            ++xruns;
            converter.reset();
            servo = {};
        }
        xrun = bus.count != 0;
    }
    q.report(q.position(), time, xruns, gaps, latency, adjust);
    if (complete)
        release(q.own->command, command);
    notify_poll();
    (void)q.event.publish();
}

bool Plan::reserve(unsigned n) {
    if (capacity >= n)
        return true;
    unsigned wanted = n;
    if (capacity <= UINT32_MAX / 2 && capacity * 2 > n)
        wanted = capacity * 2;
    auto* p = reallocarray(streams, wanted, sizeof(*streams));
    if (!p)
        return false;
    streams = static_cast<Stream**>(p);
    capacity = wanted;
    return true;
}

Plan& Engine::alternate() {
    return plans_[published_ == plans_ ? 1 : 0];
}

void Engine::publish(Plan& plan) {
    auto* previous = __atomic_exchange_n(&published_, &plan, __ATOMIC_SEQ_CST);
    tunix::service::SharedEvent{*changed_}.publish();
    // Paired with the post-publication recheck in work(). No lock crosses an
    // RPC, and even a sleeping worker wakes to retire a removed peer.
    while (__atomic_load_n(&reader_, __ATOMIC_SEQ_CST) == previous) {
        const timespec delay{0, 50000};
        nanosleep(&delay, nullptr);
    }
}

int Engine::prepare(const tunix_audio_device& d, Link* hardware) {
    period_ = d.period;
    hardware_ = hardware;
    mix_format_ = d.format;
    mix_format_.encoding = TU_AUDIO_F32;
    if (!period_ || !frame_bytes(mix_format_) || !frame_bytes(d.format))
        return EINVAL;
    if (hardware) {
        const int e = d.direction == TU_AUDIO_PLAYBACK
                          ? device_converter_.prepare(mix_format_, d.format)
                          : device_converter_.prepare(d.format, mix_format_);
        if (e)
            return e;
        release(stats_.target, lead_.reset(d.capacity, d.period));
    }
    mix_ = static_cast<float*>(calloc(period_, frame_bytes(mix_format_)));
    if (!mix_)
        return ENOMEM;
    memset(mix_, 0, size_t(period_) * frame_bytes(mix_format_));
    int fd = tunix_shm_create(page, O_CLOEXEC);
    if (fd < 0)
        return errno;
    auto* memory = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    auto error = errno;
    close(fd);
    if (memory == MAP_FAILED)
        return error;
    changed_ = new (memory) tunix::service::EventState{};
    return 0;
}

int Engine::attach(Stream& stream) {
    const bool output = stream.direction == TU_AUDIO_PLAYBACK;
    const int error = output ? stream.converter.prepare(stream.format, mix_format_, stream.async)
                             : stream.converter.prepare(mix_format_, stream.format);
    if (error)
        return error;
    // Reserve ahead of publication. Removal always fits the other array.
    auto& plan = alternate();
    if (!plan.reserve(published_->count + 1))
        return ENOMEM;
    plan.count = published_->count;
    if (plan.count)
        memcpy(plan.streams, published_->streams, plan.count * sizeof(Stream*));
    plan.streams[plan.count++] = &stream;
    if (!started_) {
        stop_ = false;
        next_ = carry_ = failure_ = 0;
        const auto e = pthread_create(&thread_, nullptr, work, this);
        if (e)
            return e;
        started_ = true;
    }
    publish(plan);
    return 0;
}

void Engine::detach(Stream& stream) {
    auto& plan = alternate();
    plan.count = 0;
    for (unsigned i = 0; i < published_->count; ++i) {
        auto* s = published_->streams[i];
        if (s != &stream)
            plan.streams[plan.count++] = s;
    }
    publish(plan);
    if (!plan.count)
        stop();
}

Engine::~Engine() {
    stop();
    if (changed_)
        munmap(changed_, page);
    free(mix_);
}

void Engine::stop() {
    if (!started_)
        return;
    release(stop_, true);
    tunix::service::SharedEvent{*changed_}.publish();
    pthread_join(thread_, nullptr);
    started_ = false;
}

tunix_audio_metrics Engine::metrics() const {
    // Diagnostic counters are independent monotonic samples, not a graph lock.
    const auto& s = stats_;
    // The driver continues consuming the last queued periods after the
    // mixer goes idle. Read its clock independently of the mixer's cursors.
    tunix_audio_status clock{};
    if (hardware_ && !hardware_->queue.observe_clock(clock)) {
        clock.xruns = acquire(s.driver_xruns);
        clock.position = acquire(s.driver_position);
        clock.timestamp_ns = acquire(s.driver_time_ns);
    }
    return {acquire(s.cycles),      acquire(s.frames),   acquire(s.late),
            acquire(s.underruns),   acquire(s.overruns), acquire(s.max_late_ns),
            acquire(s.max_busy_ns), acquire(s.busy_ns),  clock.xruns,
            clock.position,         clock.timestamp_ns,  count(),
            acquire(s.target)};
}

void* Engine::work(void* self) {
    auto& e = *static_cast<Engine*>(self);
    tunix::service::SharedEvent change{*e.changed_};
    tunix_sched_set_latency(TU_LATENCY_INTERACTIVE, 0);
    for (;;) {
        const auto generation = change.observe();
        if (acquire(e.stop_))
            break;
        auto* plan = __atomic_load_n(&e.published_, __ATOMIC_SEQ_CST);
        __atomic_store_n(&e.reader_, plan, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&e.published_, __ATOMIC_SEQ_CST) == plan)
            e.cycle(*plan, generation);
        __atomic_store_n(&e.reader_, static_cast<Plan*>(nullptr), __ATOMIC_SEQ_CST);
    }
    e.run_device(false);
    return nullptr;
}

int Engine::render(Plan& plan, uint64_t begin, uint32_t delay) {
    const auto bytes = size_t(period_) * frame_bytes(mix_format_);
    auto bus = Span{reinterpret_cast<uint8_t*>(mix_), period_};
    memset(mix_, 0, bytes);
    const auto gain = acquire(muted_) ? 0.0f : float(acquire(gain_)) / TU_AUDIO_UNITY;
    auto device = [&] {
        auto& q = hardware_->queue;
        auto slice = bus;
        if (auto e = transfer(q, device_converter_, slice, gain, false))
            return e;
        if (slice.count)
            return int(EIO);
        return q.event.publish();
    };
    if (hardware_ && !hardware_->queue.writing()) {
        if (auto e = device())
            return e;
    }
    // Virtual duplex domains feed their just-mixed period to capture readers.
    for (unsigned direction = TU_AUDIO_PLAYBACK; direction <= TU_AUDIO_CAPTURE; ++direction) {
        for (unsigned i = 0; i < plan.count; ++i) {
            auto& s = *plan.streams[i];
            if (!s.running || s.direction != direction)
                continue;
            const auto xruns = s.xruns;
            const auto source_rate =
                direction == TU_AUDIO_PLAYBACK ? s.format.rate : mix_format_.rate;
            const auto latency = frames_for(delay, mix_format_.rate, s.format.rate) +
                                 frames_for(s.converter.latency(), source_rate, s.format.rate);
            s.process(bus, begin, latency > UINT32_MAX ? UINT32_MAX : uint32_t(latency),
                      mix_format_.rate);
            if (s.xruns != xruns)
                add(direction == TU_AUDIO_PLAYBACK ? stats_.underruns : stats_.overruns);
        }
    }
    if (hardware_ && hardware_->queue.writing())
        return device();
    return 0;
}

void Engine::run_device(bool start) {
    if (!hardware_)
        return;
    auto& q = hardware_->queue;
    const auto command = acquire(q.own->command);
    const uint64_t state = start ? Command::start : Command::pause;
    if ((command & mask) == state)
        return;
    if (start)
        run_started_ = now();
    seeking_ = start && !q.writing();
    if (!start)
        lead_.idle();
    release(q.own->command, ((command & ~mask) + mask + 1) | state);
    q.event.publish();
}

void Engine::cycle(Plan& plan, uint64_t generation) {
    tunix::service::SharedEvent change{*changed_};
    bool ready = false, active = false;
    bool supplied = false;
    for (unsigned i = 0; i < plan.count; ++i) {
        auto& stream = *plan.streams[i];
        if (!stream.inspect())
            continue;
        active = true;
        supplied |= stream.draining || stream.link.queue.available();
    }
    const auto time = now();
    const auto interval = uint64_t(period_) * second / mix_format_.rate;
    if (failure_) {
        for (unsigned i = 0; i < plan.count; ++i)
            if (!plan.streams[i]->failed)
                plan.streams[i]->fail(int(failure_));
        change.wait(generation, nullptr, 0, UINT64_MAX, ready);
        return;
    }
    if (!active) {
        next_ = carry_ = 0;
        run_device(false);
        // Idle streams generally need no timer. The wait vector's ABI limit
        // affects parking only, never stream admission or active processing.
        tunix::service::DirectionalEvent* peers[TUNIX_EVENT_VECTOR_MAX_WORDS - 1];
        unsigned count = 0;
        for (unsigned i = 0; i < plan.count && count < TUNIX_EVENT_VECTOR_MAX_WORDS - 1; ++i)
            if (!plan.streams[i]->failed)
                peers[count++] = &plan.streams[i]->link.queue.event;
        const auto deadline =
            plan.count >= TUNIX_EVENT_VECTOR_MAX_WORDS ? time + interval : UINT64_MAX;
        change.wait_many(generation, peers, count, nullptr, 0, deadline, ready);
        return;
    }
    uint32_t delay = 0;
    if (hardware_) {
        auto& q = hardware_->queue;
        if (auto e = q.scan()) {
            failure_ = e;
            return;
        }
        run_device(true);
        if (seeking_ && acquire(q.peer->command) == acquire(q.own->command)) {
            // The peer has stopped publishing old DMA completions. Discard
            // residual samples up to its epoch boundary before any read.
            const auto boundary = acquire(q.peer->boundary);
            if (q.scan() || boundary < q.position() || boundary > q.observed() ||
                q.advance(uint32_t(boundary - q.position()))) {
                failure_ = EPROTO;
                return;
            }
            q.event.publish();
            seeking_ = false;
        }
        tunix_audio_status sample{};
        if (q.observe(sample)) {
            // Time from new device credit to mixer observation. Take one
            // sample per changed clock, excluding old completions seen on
            // startup. A late observation need not result in a device xrun.
            if (sample.position != acquire(stats_.driver_position) && sample.timestamp_ns &&
                sample.timestamp_ns >= run_started_ && sample.timestamp_ns <= time) {
                const auto lag = time - sample.timestamp_ns;
                peak(stats_.max_late_ns, lag);
                if (lag >= interval)
                    add(stats_.late);
            }
            release(stats_.driver_position, sample.position);
            release(stats_.driver_time_ns, sample.timestamp_ns);
            release(stats_.driver_xruns, sample.xruns);
            delay = sample.delay;
        }
        const auto buffered = q.writing() ? q.capacity() - q.available() : q.available();
        if (q.writing() && sample.timestamp_ns)
            release(stats_.target, lead_.observe(sample.position, sample.xruns, buffered, time));
        if (seeking_ || q.available() < period_ ||
            (q.writing() && buffered >= acquire(stats_.target))) {
            tunix::service::DirectionalEvent* event = &q.event;
            change.wait_many(generation, &event, 1, nullptr, 0, time + interval, ready);
            return;
        }
        // A burst of device credits can exceed an application's entire
        // ring. Do not insert silence just to hit the desired lead. When
        // nobody has supplied audio and hardware still has a period, park
        // on the producers and the next completion. An active peer with
        // data never waits for a starving one.
        if (q.writing() && !supplied && buffered >= period_) {
            tunix::service::DirectionalEvent* peers[TUNIX_EVENT_VECTOR_MAX_WORDS - 1]{&q.event};
            unsigned count = 1;
            for (unsigned i = 0; i < plan.count && count < TUNIX_EVENT_VECTOR_MAX_WORDS - 1; ++i)
                if (plan.streams[i]->running)
                    peers[count++] = &plan.streams[i]->link.queue.event;
            change.wait_many(generation, peers, count, nullptr, 0, time + interval, ready);
            return;
        }
        // Device latency may include in-flight transfers already retained
        // by the shared ring. Count an overlapping backlog only once.
        if (buffered > delay)
            delay = buffered;
    } else {
        if (time < next_) {
            change.wait(generation, nullptr, 0, next_, ready);
            return;
        }
        // Exact rational period without drift. After a late wake skip elapsed
        // periods, never spin trying to catch up to an obsolete schedule.
        if (!next_)
            next_ = time;
        const auto lag = time - next_;
        peak(stats_.max_late_ns, lag);
        if (lag >= interval) {
            add(stats_.late);
            next_ = time;
        }
        carry_ += uint64_t(period_) * second;
        next_ += carry_ / mix_format_.rate;
        carry_ %= mix_format_.rate;
    }
    failure_ = render(plan, time, delay);
    const auto ns = now() - time;
    add(stats_.cycles);
    add(stats_.frames, period_);
    add(stats_.busy_ns, ns);
    peak(stats_.max_busy_ns, ns);
}
} // namespace tunix::audio
