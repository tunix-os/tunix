// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "engine.hpp"
#include "../build_version.hpp"
#include <tunix/driver/poll_array.hpp>
#include <tunix/login.h>
#include <tunix/service.h>
#include <tunix/service_peer.h>
#include <stdio.h>
#include <limits.h>
#include <new>

namespace tunix::audio {
namespace {
template <class T> T* make() {
    auto* p = malloc(sizeof(T));
    return p ? new (p) T{} : nullptr;
}

template <class T> void destroy(T* value) {
    value->~T();
    free(value);
}

struct Principal {
    uint64_t login;
    uint32_t uid;
    bool operator==(const Principal&) const = default;
};

struct Device {
    Device* next{};
    tunix_audio_device info{};
    Engine engine;
    size_t bytes{}; ///< Mixer memory lives until the last reference to this endpoint.
    Principal owner{};
    bool retired{};
};

struct Connection {
    Connection* next{};
    uint64_t deadline{};
    Principal principal{};
    uint32_t role{};
    size_t bytes{};
    Device* device{};
    Stream edge{};
    bool play_only{}, driver{}, seat{}, reviewer{}, can_review{}, system{}, closing{};
    bool watcher{};
    int32_t pid{};
    tunix_audio_request pending{};
    uint64_t question{};

    bool recording() const {
        return device && !driver && edge.direction == TU_AUDIO_CAPTURE &&
               !(device->info.flags & TU_AUDIO_VIRTUAL);
    }
};

struct Server {
    uint64_t incarnation{}, serial{}, reviews{};
    Connection* reviewer{};
    bool changed{};
    uint64_t defaults[2]{};
    Device* devices{};
    Connection* clients{};
    size_t count{}, used{}, budget{};
    ::service::control::PollArray events;

    Device* find(const tunix_audio_config& config, Principal caller);
    void remove(Device& d);
    void retire(Connection& c);
    void describe(const Connection& c, Device& d, tunix_audio_reply& reply);
    int control(Connection& c, const tunix_audio_request& message, tunix_audio_reply& reply);
    int open(Connection& c, const tunix_audio_request& message, tunix_audio_reply& reply,
             Link::Files& pair);
    void revoke(Principal caller);
    int ask(Connection& c, tunix_audio_request message);
    bool decide(Connection& c);
    bool handle(Connection& c);
    int run(int listener);
};

Device* Server::find(const tunix_audio_config& config, Principal caller) {
    auto& e = config.endpoint;
    const bool loop = e.id == TU_AUDIO_LOOPBACK;
    if (e.provider && e.provider != incarnation)
        return nullptr;
    auto* first = static_cast<Device*>(nullptr);
    for (auto* d = devices; d; d = d->next) {
        const auto& desc = d->info;
        if (d->retired || loop != bool(desc.flags & TU_AUDIO_VIRTUAL))
            continue;
        if (loop) {
            if (caller == d->owner)
                return d;
        } else if (desc.direction == config.direction) {
            if (e.id == desc.endpoint.id)
                return d;
            if (!e.id && (!first || desc.endpoint.id < first->info.endpoint.id))
                first = d;
        }
    }
    return e.id ? nullptr : first;
}

void Server::remove(Device& d) {
    auto** slot = &devices;
    while (*slot != &d)
        slot = &(*slot)->next;
    *slot = d.next;
    used -= d.bytes;
    destroy(&d);
}

void Server::retire(Connection& c) {
    if (reviewer == &c) {
        reviewer = nullptr;
        revoke(c.principal);
    }
    if (auto* d = c.device) {
        if (c.driver || c.recording())
            changed = true;
        if (c.driver) {
            // First quiesce the clock owner. Only then can the driver mapping
            // disappear or a new endpoint become default.
            d->retired = true;
            auto& selected = defaults[d->info.direction - 1];
            if (selected == d->info.endpoint.id)
                selected = 0;
            d->engine.stop();
            for (auto* s = clients; s; s = s->next) {
                if (s == &c || s->device != d)
                    continue;
                s->edge.fail(ENODEV);
                // Wake FD-only clients too. Retirement cannot depend on a
                // crashed or unresponsive client acknowledging device loss.
                s->closing = true;
            }
        } else {
            d->engine.detach(c.edge);
        }
        if (!d->engine.count() && (d->retired || (d->info.flags & TU_AUDIO_VIRTUAL)))
            remove(*d);
    }
    used -= c.bytes;
    --count;
    destroy(&c);
}

void Server::describe(const Connection& c, Device& d, tunix_audio_reply& reply) {
    reply.device = d.info;
    if (!(d.info.flags & TU_AUDIO_VIRTUAL)) {
        tunix_audio_config config{};
        config.direction = d.info.direction;
        config.endpoint.id = defaults[config.direction - 1];
        if (find(config, {}) == &d)
            reply.device.flags |= TU_AUDIO_DEFAULT;
    }
    // The route list is public, recording activity belongs to the active
    // seat. An unprivileged observer cannot infer it from hardware counters.
    if (d.info.direction == TU_AUDIO_CAPTURE && !c.system && !c.seat &&
        !(d.info.flags & TU_AUDIO_VIRTUAL))
        return;
    reply.metrics = d.engine.metrics();
    if (reply.metrics.streams)
        reply.device.flags |= TU_AUDIO_RUNNING;
}

int Server::control(Connection& c, const tunix_audio_request& message, tunix_audio_reply& reply) {
    const auto& config = message.config;
    const auto id = config.endpoint;
    if (id.provider && id.provider != incarnation)
        return ESTALE;
    if (message.operation == TU_AUDIO_NEXT) {
        Device* next = nullptr;
        for (auto* d = devices; d; d = d->next) {
            auto key = d->info.endpoint.id;
            if (!d->retired && key != TU_AUDIO_LOOPBACK && key > id.id &&
                (!c.play_only || d->info.direction == TU_AUDIO_PLAYBACK) &&
                (!next || key < next->info.endpoint.id))
                next = d;
        }
        if (!next)
            return ENOENT;
        describe(c, *next, reply);
        return 0;
    }
    if (message.operation == TU_AUDIO_WATCH) {
        if ((!c.seat && !c.system) || c.role)
            return EACCES;
        c.watcher = true;
        return 0;
    }
    if (message.operation == TU_AUDIO_REVIEW) {
        if (!c.can_review || reviewer)
            return c.can_review ? EBUSY : EPERM;
        reviewer = &c;
        c.reviewer = true;
        return 0;
    }
    if (message.operation == TU_AUDIO_REVOKE_CAPTURE) {
        if (!c.seat)
            return EACCES;
        revoke(c.principal);
        return 0;
    }
    if (!direction(config.direction))
        return EINVAL;
    auto selector = config;
    if (!selector.endpoint.id)
        selector.endpoint.id = defaults[selector.direction - 1];
    auto* d = find(selector, c.principal);
    if (!d)
        return ENODEV;
    if (message.operation == TU_AUDIO_STATS) {
        describe(c, *d, reply);
        return 0;
    }
    if ((!c.system && !c.seat) || id.id == TU_AUDIO_LOOPBACK || c.role)
        return EPERM;
    switch (message.operation) {
    case TU_AUDIO_SET_DEFAULT:
        defaults[config.direction - 1] = d->info.endpoint.id;
        break;
    case TU_AUDIO_SET_VOLUME:
        if (message.value > TU_AUDIO_UNITY)
            return EINVAL;
        d->info.volume = uint32_t(message.value);
        break;
    // Relative changes must serialize with sliders and other clients here.
    // A wheel or key repeat can arrive before a previous change was observed.
    case TU_AUDIO_GAIN_UP:
    case TU_AUDIO_GAIN_DOWN: {
        if (message.value > TU_AUDIO_UNITY)
            return EINVAL;
        const auto amount = uint32_t(message.value);
        auto& gain = d->info.volume;
        if (message.operation == TU_AUDIO_GAIN_UP)
            gain = amount >= TU_AUDIO_UNITY - gain ? TU_AUDIO_UNITY : gain + amount;
        else
            gain = amount >= gain ? 0 : gain - amount;
        break;
    }
    case TU_AUDIO_FLIP_MUTE:
        if (message.value)
            return EINVAL;
        d->info.flags ^= TU_AUDIO_MUTED;
        break;
    case TU_AUDIO_SET_MUTE:
        if (message.value > 1)
            return EINVAL;
        if (message.value)
            d->info.flags |= TU_AUDIO_MUTED;
        else
            d->info.flags &= ~TU_AUDIO_MUTED;
        break;
    default:
        return EINVAL;
    }
    changed = true;
    d->engine.volume(d->info.volume, d->info.flags & TU_AUDIO_MUTED);
    describe(c, *d, reply);
    return 0;
}

int Server::open(Connection& c, const tunix_audio_request& message, tunix_audio_reply& reply,
                 Link::Files& pair) {
    auto config = message.config;
    const auto stride = frame_bytes(config.format);
    if (!stride || !direction(config.direction) || (config.flags & ~TU_AUDIO_ASYNC) ||
        !memchr(config.name, 0, sizeof(config.name)))
        return EINVAL;
    const bool driver = message.operation == TU_AUDIO_EXPORT;
    if (config.flags && (driver || config.direction != TU_AUDIO_PLAYBACK))
        return EINVAL;
    if (driver != (c.role == TU_ROLE_AUDIO_DRIVER || c.role == TU_ROLE_USB_AUDIO_DRIVER))
        return EPERM;
    const auto endpoint = config.endpoint;
    if (endpoint.provider && endpoint.provider != incarnation)
        return ESTALE;
    const bool loop = endpoint.id == TU_AUDIO_LOOPBACK;
    if (driver && (endpoint.id || endpoint.provider || !config.period ||
                   config.capacity / config.period < 2 || config.capacity % config.period))
        return EINVAL;
    if (!driver && !loop && config.direction == TU_AUDIO_CAPTURE && !c.system && !c.question)
        return EACCES;

    if (!endpoint.id && !driver)
        config.endpoint.id = defaults[config.direction - 1];
    Device* d = driver ? nullptr : find(config, c.principal);
    if (!d && !loop && !driver)
        return ENODEV;

    tunix_audio_device desc{};
    if (d)
        desc = d->info;
    else {
        if (serial == UINT64_MAX - 1)
            return EOVERFLOW;
        desc.endpoint = {incarnation, loop ? TU_AUDIO_LOOPBACK : ++serial};
        desc.volume = TU_AUDIO_UNITY;
        desc.direction = config.direction;
        if (loop) {
            // A software diagnostic bus is isolated by login, never eligible
            // as a system default and never fed by a physical input.
            desc.flags = TU_AUDIO_VIRTUAL;
            desc.format = {48000, 2, TU_AUDIO_F32, 3};
            desc.period = 240;
            desc.capacity = 4 * desc.period;
            strcpy(desc.name, "Private loopback");
        } else {
            desc.format = config.format;
            desc.period = config.period;
            desc.capacity = config.capacity;
            memcpy(desc.name, config.name, sizeof(config.name));
        }
    }
    auto period = frames_for(desc.period, desc.format.rate, config.format.rate);
    if (!config.period) {
        if (period > UINT32_MAX)
            return EOVERFLOW;
        config.period = uint32_t(period);
    }
    if (!config.capacity) {
        if (config.period > UINT32_MAX / 4)
            return EOVERFLOW;
        config.capacity = config.period * 4;
    }
    if (config.capacity < config.period)
        return EINVAL;

    // Account the ring, feedback page, filter, matrix and bus before
    // populating any of them. A private loopback may outlive the open which
    // created it. Charge its bus once, separately from the stream.
    const auto backing = storage(config.capacity, stride);
    if (!backing || backing > budget - used)
        return ENOBUFS;
    const bool producer = (config.direction == TU_AUDIO_CAPTURE) != driver;
    auto bus = desc.format;
    bus.encoding = TU_AUDIO_F32;
    size_t dsp;
    if (const int e = Converter::cost(producer ? bus : config.format,
                                      producer ? config.format : bus, config.flags, dsp))
        return e;
    const auto charge = backing + page + dsp;
    if (charge > budget - used)
        return ENOBUFS;
    const auto clock = d ? 0 : page + size_t(desc.period) * frame_bytes(bus);
    if (clock > budget - used - charge)
        return ENOBUFS;
    auto& edge = c.edge;
    edge.async = config.flags & TU_AUDIO_ASYNC;
    edge.format = config.format;
    edge.direction = config.direction;
    if (auto e = edge.link.setup(pair, config.capacity, stride, producer, true))
        return e;
    const bool fresh = !d;
    if (fresh) {
        d = make<Device>();
        if (!d)
            return ENOMEM;
        d->info = desc;
        d->owner = c.principal;
        if (auto e = d->engine.prepare(desc, driver ? &edge.link : nullptr)) {
            destroy(d);
            return e;
        }
    }
    if (!driver) {
        if (auto e = d->engine.attach(edge)) {
            if (fresh)
                destroy(d);
            return e;
        }
    }
    if (fresh) {
        d->bytes = clock;
        used += clock;
        d->next = devices;
        devices = d;
    }
    c.device = d;
    c.driver = driver;
    if (driver || c.recording())
        changed = true;
    used += charge;
    c.bytes = charge;
    reply.device = desc;
    reply.device.direction = config.direction;
    reply.device.format = config.format;
    reply.device.period = config.period;
    reply.device.capacity = config.capacity;
    return 0;
}

void Server::revoke(Principal caller) {
    for (auto* s = clients; s; s = s->next) {
        if (s->closing || s->principal != caller || !(s->recording() || s->question))
            continue;
        s->closing = true;
        if (s->device) {
            // Confirm that the last mix using this ring has retired before
            // acknowledging revoke. The control loop reaps the FD separately.
            s->device->engine.detach(s->edge);
            s->device = nullptr;
            s->edge.fail(ECANCELED);
            changed = true;
        } else {
            const tunix_audio_reply reply{TU_AUDIO_PROTOCOL, ECANCELED, {}, {}};
            (void)::service::control::send(s->edge.link.control, &reply, sizeof(reply));
        }
    }
}

int Server::ask(Connection& c, tunix_audio_request message) {
    if (!c.seat || c.role || !reviewer || reviewer->principal != c.principal)
        return EACCES;
    auto& config = message.config;
    if (config.endpoint.provider && config.endpoint.provider != incarnation)
        return ESTALE;
    if (!config.endpoint.id)
        config.endpoint.id = defaults[TU_AUDIO_CAPTURE - 1];
    auto* d = find(config, c.principal);
    if (!d)
        return ENODEV;
    // Reject impossible or malformed requests before drawing a prompt.
    // Revalidate the full open (including available RAM) after approval.
    auto bus = d->info.format;
    bus.encoding = TU_AUDIO_F32;
    size_t dsp;
    if (config.flags || !memchr(config.name, 0, sizeof(config.name)) ||
        (config.capacity && config.capacity < config.period))
        return EINVAL;
    if (const auto error = Converter::cost(bus, config.format, false, dsp))
        return error;
    if (reviews == UINT64_MAX)
        return EOVERFLOW;
    config.endpoint = d->info.endpoint; // freeze device identity through review
    tunix_audio_review question{++reviews, config.endpoint.id, c.pid, 0};
    if (::service::control::send(reviewer->edge.link.control, &question, sizeof(question)) !=
        sizeof(question))
        return EBUSY;
    c.pending = message;
    c.question = question.serial;
    c.deadline = now() + 30000000000;
    return 0;
}

bool Server::decide(Connection& c) {
    tunix_audio_request request{};
    const auto bytes =
        recv(c.edge.link.control, &request, sizeof(request), MSG_DONTWAIT | MSG_TRUNC);
    if (bytes == sizeof(request)) {
        if (request.version != TU_AUDIO_PROTOCOL ||
            (request.operation != TU_AUDIO_GAIN_UP && request.operation != TU_AUDIO_GAIN_DOWN &&
             request.operation != TU_AUDIO_FLIP_MUTE))
            return false;
        request.config = {};
        request.config.direction = TU_AUDIO_PLAYBACK;
        tunix_audio_reply ignored{};
        control(c, request, ignored);
        return true;
    }
    tunix_audio_review answer{};
    memcpy(&answer, &request, sizeof(answer));
    if (bytes != sizeof(answer) || !answer.serial || answer.approved > 1)
        return false;
    for (auto* s = clients; s; s = s->next) {
        if (s->question != answer.serial || s->closing || s->device)
            continue;
        if (s->principal != c.principal || s->pending.config.endpoint.id != answer.endpoint ||
            s->pid != answer.pid || now() >= s->deadline)
            return true;
        Link::Files pair;
        tunix_audio_reply reply{TU_AUDIO_PROTOCOL, 0, {}, {}};
        reply.error = answer.approved ? open(*s, s->pending, reply, pair) : EACCES;
        s->question = 0;
        if (reply_with_files(s->edge.link.control, reply, pair) || reply.error)
            s->closing = true;
        break;
    }
    return true; // A late answer never applies to a new request.
}

bool Server::handle(Connection& c) {
    if (c.reviewer)
        return decide(c);
    if (c.question || c.watcher)
        return false;
    const int fd = c.edge.link.control;
    tunix_audio_request message{};
    // No request carries descriptors. The peer cannot supply mutable storage
    // or redirect a mixer to an object of its own choosing.
    auto n = recv(fd, &message, sizeof(message), MSG_DONTWAIT | MSG_TRUNC);
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return true;
    if (n != sizeof(message) || message.version != TU_AUDIO_PROTOCOL)
        return false;
    Link::Files pair;
    tunix_audio_reply reply{TU_AUDIO_PROTOCOL, 0, {}, {}};
    const bool stream = message.operation == TU_AUDIO_OPEN || message.operation == TU_AUDIO_EXPORT;
    // Only defaults and the login-local test bus can be opened by name.
    // A device serial without its provider generation is ambiguous on restart.
    const auto endpoint = message.config.endpoint;
    if (endpoint.id && endpoint.id != TU_AUDIO_LOOPBACK && !endpoint.provider)
        reply.error = EINVAL;
    else if (c.play_only && message.operation != TU_AUDIO_NEXT &&
             ((message.operation != TU_AUDIO_OPEN && message.operation != TU_AUDIO_STATS) ||
              message.config.direction != TU_AUDIO_PLAYBACK))
        reply.error = EACCES;
    else if (message.operation == TU_AUDIO_OPEN && message.config.direction == TU_AUDIO_CAPTURE &&
             message.config.endpoint.id != TU_AUDIO_LOOPBACK && !c.system) {
        reply.error = ask(c, message);
        if (!reply.error)
            return true;
    } else
        reply.error = stream ? open(c, message, reply, pair) : control(c, message, reply);
    if (reply_with_files(fd, reply, pair))
        return false;
    return (stream || c.reviewer || c.watcher) && !reply.error;
}

int Server::run(int listener) {
    const long pages = sysconf(_SC_PHYS_PAGES);
    if (pages <= 0)
        return ENOMEM;
    budget = size_t(pages) * page / 32;
    for (;;) {
        auto* set = events.data;
        set[0] = {4, POLLIN, 0};
        set[1] = {listener, POLLIN, 0};
        size_t n = 2;
        auto time = now();
        uint64_t deadline = UINT64_MAX;
        for (auto* c = clients; c; c = c->next) {
            set[n++] = {c->edge.link.control, POLLIN, 0};
            // Notifications are hints. If the control queue is full it
            // already holds an unread invalidation. Refresh by enumeration.
            if (changed && c->watcher && !c->closing) {
                const char token = 1;
                if (send(c->edge.link.control, &token, 1, MSG_DONTWAIT | MSG_NOSIGNAL) != 1 &&
                    errno != EAGAIN)
                    c->closing = true;
            }
            if (c->closing)
                deadline = 0;
            if (!c->device && !c->reviewer && !c->watcher && c->deadline < deadline)
                deadline = c->deadline;
        }
        changed = false;
        int timeout = deadline == UINT64_MAX ? -1
                      : deadline <= time     ? 0
                                             : int((deadline - time + 999999) / 1000000);
        if (poll(set, n, timeout) < 0) {
            if (errno == EINTR)
                continue;
            return errno;
        }
        if (set[0].revents)
            return 0;
        n = 2;
        time = now();
        for (auto** slot = &clients; *slot;) {
            auto& c = **slot;
            const auto flags = set[n++].revents;
            if (c.question && !c.closing && !flags && time >= c.deadline) {
                // An unresponsive reviewer is a timeout, not a malformed reply.
                const tunix_audio_reply reply{TU_AUDIO_PROTOCOL, ETIMEDOUT, {}, {}};
                (void)::service::control::send(c.edge.link.control, &reply, sizeof(reply));
            }
            if (c.closing || (flags && (c.device || !(flags & POLLIN) || !handle(c))) ||
                (!c.device && !c.reviewer && !c.watcher && time >= c.deadline)) {
                *slot = c.next;
                retire(c);
            } else
                slot = &c.next;
        }
        if (!set[1].revents)
            continue;
        const int fd = tunix_service_accept(listener, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) {
            if (errno != EINTR && errno != EAGAIN) {
                const timespec backoff{0, 10000000};
                nanosleep(&backoff, nullptr);
            }
            continue;
        }
        tunix_login_peer peer{};
        tunix_service_peer service{};
        socklen_t a = sizeof(peer), b = sizeof(service);
        if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_LOGIN_PEER, &peer, &a) || a != sizeof(peer) ||
            getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &service, &b) ||
            b != sizeof(service) || !(service.flags & TUNIX_SERVICE_PEER_AUDIO) ||
            service.provider != incarnation || !service.image ||
            service.incarnation != peer.process || !events.reserve(count + 3)) {
            close(fd);
            continue;
        }
        auto* c = make<Connection>();
        if (!c) {
            close(fd);
            continue;
        }
        c->edge.link.control = fd;
        c->deadline = now() + 5000000000;
        c->principal = {peer.login.identity, peer.uid};
        c->role = service.role;
        c->pid = peer.pid;
        c->system = !peer.uid && !peer.real_uid && !peer.login.identity;
        c->play_only = service.flags & TUNIX_SERVICE_PEER_AUDIO_PLAY_ONLY;
        c->seat = service.flags & TUNIX_SERVICE_PEER_AUDIO_SEAT;
        c->can_review = c->seat && (service.flags & TUNIX_SERVICE_PEER_AUDIO_REVIEW);
        c->next = clients;
        clients = c;
        ++count;
    }
}
} // namespace
} // namespace tunix::audio

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "audio-srv"))
        return 0;
    if (tunix_service_role() != TU_ROLE_AUDIO || argc != 3 || strcmp(argv[1], "--service-provider"))
        return 77;
    tunix::audio::Server state;
    state.incarnation = strtoull(argv[2], nullptr, 10);
    const int listener =
        tunix_service_listen(3, TU_AUDIO_SERVICE, SOCK_SEQPACKET | SOCK_NONBLOCK, UINT32_MAX);
    if (!state.incarnation || listener < 0)
        return 1;
    close(3);
    if (write(5, "\1", 1) != 1)
        return 2;
    close(5);
    const auto error = state.run(listener);
    if (error)
        dprintf(2, "audio-srv: control loop failed errno=%d\n", error);
    while (state.clients) {
        auto* c = state.clients;
        state.clients = c->next;
        state.retire(*c);
    }
    close(listener);
    return error ? 1 : 0;
}
