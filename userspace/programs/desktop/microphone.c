// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include <tunix/audio_protocol.h>
#include <tunix/ipc.h>

// The reviewer is distinct from the shell. Its connected socket is bound to
// this compositor image and this activation of the physical login. Missing
// audio, a nested compositor or a locked session must not block the desktop.
struct Microphone {
    struct Desktop* desktop;
    struct wl_event_source *socket, *timer;
    int fd;
    bool ready;
    struct tunix_audio_review pending;
};

static void drop(struct Microphone* m) {
    if (m->socket) {
        wl_event_source_remove(m->socket);
        m->socket = NULL;
    }
    if (m->fd >= 0)
        close(m->fd);
    m->fd = -1;
    m->ready = false;
    m->pending.serial = 0;
    dismiss_prompt(m->desktop, m);
    if (m->timer)
        wl_event_source_timer_update(m->timer, 2000);
}

// Reuse the seat channel for multimedia keys. The compositor never launches
// a process, waits for a reply or retries a possibly executed adjustment.
void audio_shortcut(struct Desktop* desktop, const char* action) {
    struct Microphone* m = desktop->microphone;
    if (!m || !m->ready)
        return;
    struct tunix_audio_request r = {.version = TU_AUDIO_PROTOCOL};
    if (!strcmp(action, "audio-mute"))
        r.operation = TU_AUDIO_FLIP_MUTE;
    else {
        r.operation = !strcmp(action, "audio-raise") ? TU_AUDIO_GAIN_UP : TU_AUDIO_GAIN_DOWN;
        r.value = TU_AUDIO_UNITY / 20;
    }
    if (send(m->fd, &r, sizeof(r), MSG_DONTWAIT | MSG_NOSIGNAL) < 0 && errno != EAGAIN)
        drop(m);
}

static void answer(void* data, bool yes) {
    struct Microphone* m = data;
    if (!m->pending.serial)
        return;
    wl_event_source_timer_update(m->timer, 0);
    struct tunix_audio_review reply = m->pending;
    m->pending.serial = 0;
    reply.approved = yes;
    if (send(m->fd, &reply, sizeof(reply), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(reply))
        drop(m);
}

static int review(int fd, uint32_t mask, void* data) {
    struct Microphone* m = data;
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        drop(m);
        return 0;
    }
    if (!m->ready) {
        struct tunix_audio_reply reply;
        if (recv(fd, &reply, sizeof(reply), MSG_DONTWAIT | MSG_TRUNC) != sizeof(reply) ||
            reply.version != TU_AUDIO_PROTOCOL || reply.error)
            drop(m);
        else {
            m->ready = true;
            wl_event_source_timer_update(m->timer, 0);
        }
        return 0;
    }
    struct tunix_audio_review q;
    if (recv(fd, &q, sizeof(q), MSG_DONTWAIT | MSG_TRUNC) != sizeof(q) || !q.serial ||
        !q.endpoint || q.pid <= 0 || q.approved) {
        drop(m);
        return 0;
    }
    if (m->pending.serial) {
        if (send(fd, &q, sizeof(q), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(q))
            drop(m);
        return 0;
    }
    m->pending = q;
    char label[128];
    snprintf(label, sizeof(label), "Allow PID %d to record from audio input %llu for this stream?",
             q.pid, (unsigned long long)q.endpoint);
    if (!start_prompt(m->desktop, label, answer, m))
        answer(m, false);
    else
        wl_event_source_timer_update(m->timer, 28000);
    return 0;
}

static int connect_reviewer(void* data) {
    struct Microphone* m = data;
    if (m->pending.serial) {
        // Dismissal deliberately skips the completion callback. Resolve this
        // request here so a timeout cannot leave the reviewer permanently busy.
        dismiss_prompt(m->desktop, m);
        answer(m, false);
        return 0;
    }
    if (m->fd >= 0) {
        drop(m);
        return 0;
    }
    const struct tunix_audio_request req = {
        .version = TU_AUDIO_PROTOCOL,
        .operation = TU_AUDIO_REVIEW,
    };
    m->fd = tunix_service_connect(TU_AUDIO_SEAT_SCOPE, TU_AUDIO_SERVICE, O_CLOEXEC | O_NONBLOCK);
    struct wl_event_loop* loop = wl_display_get_event_loop(m->desktop->display);
    if (m->fd < 0 || send(m->fd, &req, sizeof(req), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(req) ||
        !(m->socket = wl_event_loop_add_fd(loop, m->fd, WL_EVENT_READABLE, review, m)))
        drop(m);
    else
        wl_event_source_timer_update(m->timer, 5000);
    return 0;
}

void start_microphone(struct Desktop* desktop) {
    struct Microphone* m = calloc(1, sizeof(*m));
    if (!m)
        return;
    m->fd = -1;
    m->desktop = desktop;
    m->timer =
        wl_event_loop_add_timer(wl_display_get_event_loop(desktop->display), connect_reviewer, m);
    if (!m->timer) {
        free(m);
        return;
    }
    desktop->microphone = m;
    connect_reviewer(m);
}

void stop_microphone(struct Desktop* desktop) {
    struct Microphone* m = desktop->microphone;
    if (!m)
        return;
    wl_event_source_remove(m->timer);
    m->timer = NULL;
    drop(m);
    free(m);
    desktop->microphone = NULL;
}
