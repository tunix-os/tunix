// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/audio_control.h>
#include <tunix/driver/audio_link.hpp>
#include <new>
#include <stdlib.h>

using namespace tunix::audio;

struct tunix_audio_stream {
    Link link;
    uint64_t command{};
    uint32_t loan{};
};

namespace {
int fail(int e) {
    errno = e;
    return -1;
}

// Only drain a token when the stream is no longer ready. A crossing during
// acknowledgement may cause a stale wake, never an unobserved transition.
void update_poll(tunix_audio_stream* s) {
    auto& q = s->link.queue;
    const auto minimum = acquire(q.own->poll_minimum);
    if (minimum && q.available() >= minimum)
        return;
    const auto sent = acquire(q.peer->poll_token);
    if (acquire(q.own->poll_token) == sent)
        return;
    char token;
    if (recv(s->link.control, &token, 1, MSG_DONTWAIT) == 1)
        release(q.own->poll_token, sent);
}

int change(tunix_audio_stream* s, Command state, uint64_t deadline = 0) {
    if (!s || s->loan)
        return fail(s ? EBUSY : EINVAL);
    auto& q = s->link.queue;
    if (const int error = q.scan())
        return fail(error);
    if (s->command >= UINT64_MAX - mask)
        return fail(EOVERFLOW);
    s->command = ((s->command & ~mask) + mask + 1) | state;
    release(q.own->command, s->command);
    if (const int e = q.event.publish())
        return fail(e);
    if (state == Command::start)
        return 0;
    if (state != Command::drain)
        deadline = now() + 5000000000;
    for (;;) {
        if (auto e = q.scan())
            return fail(e);
        if (acquire(q.peer->command) == s->command)
            break;
        if (auto e = s->link.wait(deadline))
            return fail(e);
    }
    if (state == Command::flush && !q.writing()) {
        // Observe the last capture cursor after receiving the stop ack.
        if (auto e = q.scan())
            return fail(e);
        if (auto e = q.advance(q.available()))
            return fail(e);
    }
    return 0;
}
}

int tunix_audio_watch() {
    Link link;
    tunix_audio_reply reply{};
    if (auto e = request(link, {TU_AUDIO_PROTOCOL, TU_AUDIO_WATCH, {}, 0}, reply))
        return fail(e);
    const auto fd = link.control;
    link.control = -1;
    return fd;
}

int tunix_audio_changed(int fd) {
    int dirty = 0;
    for (;;) {
        char token;
        const auto n = recv(fd, &token, 1, MSG_DONTWAIT | MSG_TRUNC);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN)
            return dirty;
        if (n != 1 || token != 1)
            return fail(n < 0 ? errno : n == 0 ? EPIPE : EPROTO);
        dirty = 1;
    }
}

int tunix_audio_next(tunix_audio_endpoint* after, tunix_audio_device* result) {
    if (!after || !result)
        return fail(EINVAL);
    Link channel;
    tunix_audio_request message{TU_AUDIO_PROTOCOL, TU_AUDIO_NEXT, {}, 0};
    message.config.endpoint = *after;
    tunix_audio_reply reply{};
    if (int e = request(channel, message, reply))
        return fail(e);
    *result = reply.device;
    *after = result->endpoint;
    return 0;
}

int tunix_audio_get_device(tunix_audio_endpoint endpoint, uint32_t dir, tunix_audio_device* d) {
    if (!direction(dir) || !d)
        return fail(EINVAL);
    Link channel;
    tunix_audio_request message{TU_AUDIO_PROTOCOL, TU_AUDIO_STATS, {}, 0};
    message.config.endpoint = endpoint;
    message.config.direction = dir;
    tunix_audio_reply reply{};
    if (int e = request(channel, message, reply))
        return fail(e);
    *d = reply.device;
    return 0;
}

int tunix_audio_set(tunix_audio_endpoint endpoint, uint32_t dir, uint32_t setting, uint32_t value) {
    if (!direction(dir))
        return fail(EINVAL);
    Link channel;
    tunix_audio_request message{TU_AUDIO_PROTOCOL, 0, {}, value};
    message.config.endpoint = endpoint;
    message.config.direction = dir;
    switch (setting) {
    case TU_AUDIO_VOLUME:
        message.operation = TU_AUDIO_SET_VOLUME;
        break;
    case TU_AUDIO_MUTE:
        message.operation = TU_AUDIO_SET_MUTE;
        break;
    case TU_AUDIO_RAISE:
        message.operation = TU_AUDIO_GAIN_UP;
        break;
    case TU_AUDIO_LOWER:
        message.operation = TU_AUDIO_GAIN_DOWN;
        break;
    case TU_AUDIO_TOGGLE_MUTE:
        message.operation = TU_AUDIO_FLIP_MUTE;
        break;
    case TU_AUDIO_DEFAULT_ROUTE:
        message.operation = TU_AUDIO_SET_DEFAULT;
        break;
    case TU_AUDIO_STOP_RECORDINGS:
        message.operation = TU_AUDIO_REVOKE_CAPTURE;
        break;
    default:
        return fail(EINVAL);
    }
    tunix_audio_reply reply{};
    if (int e = request(channel, message, reply))
        return fail(e);
    return 0;
}

int tunix_audio_open(tunix_audio_config* config, tunix_audio_stream** result) {
    if (!config || !result || !direction(config->direction) || !frame_bytes(config->format) ||
        (config->flags & ~TU_AUDIO_ASYNC) || !memchr(config->name, 0, sizeof(config->name)))
        return fail(EINVAL);
    auto* p = malloc(sizeof(tunix_audio_stream));
    if (!p)
        return fail(ENOMEM);
    auto* s = new (p) tunix_audio_stream{};
    tunix_audio_reply reply{};
    if (int e = request(s->link, {TU_AUDIO_PROTOCOL, TU_AUDIO_OPEN, *config, 0}, reply)) {
        tunix_audio_close(s);
        return fail(e);
    }
    config->capacity = reply.device.capacity;
    config->period = reply.device.period;
    config->endpoint = reply.device.endpoint;
    *result = s;
    return 0;
}

void tunix_audio_close(tunix_audio_stream* s) {
    if (!s)
        return;
    s->~tunix_audio_stream();
    free(s);
}

int tunix_audio_start(tunix_audio_stream* s) {
    return change(s, Command::start);
}

int tunix_audio_pause(tunix_audio_stream* s) {
    return change(s, Command::pause);
}

int tunix_audio_flush(tunix_audio_stream* s) {
    return change(s, Command::flush);
}

int tunix_audio_drain(tunix_audio_stream* s, uint64_t deadline) {
    if (!s || !s->link.queue.writing() || (s->command & mask) != Command::start)
        return fail(EINVAL);
    return change(s, Command::drain, deadline);
}

int tunix_audio_query(tunix_audio_stream* s, tunix_audio_status* status) {
    if (!s || !status)
        return fail(EINVAL);
    auto& q = s->link.queue;
    if (auto e = q.scan())
        return fail(e);
    if (!q.observe(*status) && !q.observe(*status))
        return fail(EAGAIN);
    const auto frames = q.writing() ? q.capacity() - q.available() : q.available();
    status->delay += frames <= UINT32_MAX - status->delay ? frames : UINT32_MAX - status->delay;
    return 0;
}

int tunix_audio_poll_fd(tunix_audio_stream* s, uint32_t minimum) {
    if (!s || minimum > s->link.queue.capacity())
        return fail(EINVAL);
    auto& q = s->link.queue;
    if (const int e = q.scan())
        return fail(e);
    // Once enabled an old token may race with disable. Observe hangup rather
    // than readability when parking future native waits.
    s->link.polling = true;
    release(q.own->poll_minimum, minimum);
    update_poll(s);
    (void)q.event.publish();
    return s->link.control;
}

int tunix_audio_wait(tunix_audio_stream* s, uint32_t minimum, uint64_t deadline) {
    if (!s || !minimum || minimum > s->link.queue.capacity())
        return fail(EINVAL);
    if (s->loan)
        return fail(EBUSY);
    auto& q = s->link.queue;
    for (;;) {
        if (auto e = q.scan())
            return fail(e);
        if (q.available() >= minimum)
            return 0;
        if (!deadline)
            return fail(EAGAIN);
        if (deadline != UINT64_MAX && now() >= deadline)
            return fail(ETIMEDOUT);
        if (auto e = s->link.wait(deadline))
            return fail(e);
    }
}

int tunix_audio_begin(tunix_audio_stream* s, void** data, uint32_t* frames) {
    if (!s || !data || !frames || !*frames)
        return fail(EINVAL);
    if (s->loan)
        return fail(EBUSY);
    auto& q = s->link.queue;
    if (auto e = q.scan())
        return fail(e);
    auto span = q.span();
    if (!span.count)
        return fail(EAGAIN);
    if (*frames > span.count)
        *frames = span.count;
    *data = span.data;
    s->loan = *frames;
    return 0;
}

int tunix_audio_commit(tunix_audio_stream* s, uint32_t frames) {
    if (!s || !s->loan || frames > s->loan)
        return fail(EINVAL);
    s->loan = 0;
    if (!frames)
        return 0;
    if (auto e = s->link.queue.advance(frames))
        return fail(e);
    if (s->link.polling)
        update_poll(s);
    // Commit is irreversible. A missed wake cannot make a caller retry it.
    (void)s->link.queue.event.publish();
    return 0;
}

int tunix_audio_volume(tunix_audio_stream* s, uint32_t gain) {
    if (!s || gain > TU_AUDIO_UNITY)
        return fail(EINVAL);
    release(s->link.queue.own->gain, gain);
    return 0;
}

uint32_t tunix_audio_frame_bytes(const tunix_audio_format* format) {
    return format ? frame_bytes(*format) : 0;
}
