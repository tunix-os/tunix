// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/epoll.h>
#include <tunix/event.h>
#include <tunix/socket_options.h>

static_assert(EPOLLRDHUP == TU_POLLRDHUP);
static_assert(sizeof(epoll_event) == sizeof(tunix_ready_event));
static_assert(offsetof(epoll_event, data) == offsetof(tunix_ready_event, token));

extern "C" {
int epoll_create(int size) {
    if (size <= 0) {
        errno = EINVAL;
        return -1;
    }
    return epoll_create1(0);
}

int epoll_create1(int flags) {
    return tunix_event_set_create(unsigned(flags));
}

int epoll_ctl(int set, int operation, int source, epoll_event* event) {
    unsigned native;
    switch (operation) {
    case EPOLL_CTL_ADD:
        native = TUNIX_EVENT_ADD;
        break;
    case EPOLL_CTL_MOD:
        native = TUNIX_EVENT_MODIFY;
        break;
    case EPOLL_CTL_DEL:
        native = TUNIX_EVENT_DELETE;
        break;
    default:
        errno = EINVAL;
        return -1;
    }
    return tunix_event_set_control(set, native, source,
                                   reinterpret_cast<const tunix_ready_event*>(event));
}

int epoll_pwait(int set, epoll_event* output, int count, int timeout, const sigset_t* mask) {
    return tunix_event_set_wait(set, reinterpret_cast<tunix_ready_event*>(output), count, timeout,
                                mask);
}

int epoll_wait(int set, epoll_event* output, int count, int timeout) {
    return epoll_pwait(set, output, count, timeout, nullptr);
}
}
