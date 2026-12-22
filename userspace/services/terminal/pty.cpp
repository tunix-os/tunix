// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "pty.hpp"
#include "line.hpp"
#include "pty_status.hpp"
#include <tunix/terminal_direct.h>
#include <tunix/pty_service.h>
#include <tunix/internal/object_index.hpp>
#include "../../libc/wait_internal.hpp"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <new>

namespace terminal_service {
namespace {
uint64_t now() {
    timespec time{};
    if (clock_gettime(CLOCK_MONOTONIC, &time))
        _exit(11);
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

struct Client {
    Client* next = nullptr;
    uint64_t identity = 0, token = 0, deadline = 0;
    uint32_t seen = 0;
    unsigned peer = 0;
    const tunix_terminal_control_page* control = nullptr;
    const tunix_terminal_request_page* request = nullptr;
    tunix_terminal_response_page* response = nullptr;
};

struct Endpoint {
    tunix::internal::ObjectNode index;
    Endpoint *direct_previous = nullptr, *direct_next = nullptr;
    uint64_t identity = 0;
    Line line;
    Transactions master;
    Client* clients = nullptr;
    Client* cursor = nullptr;
    unsigned client_count = 0;
    tunix_winsize size{25, 80, 0, 0};
    const tunix_pty_watch* watch = nullptr;
    tunix_pty_status* status = nullptr;
    PtyPublication publication;

    Endpoint() {
        Settings raw;
        raw.canonical = raw.echo = raw.echo_newline = raw.cr_to_nl = raw.output_post =
            raw.nl_to_crnl = raw.signals = raw.extensions = raw.echo_control = false;
        master.configure(raw, true);
    }

    ~Endpoint() {
        while (clients) {
            auto* old = clients;
            clients = old->next;
            delete_client(old);
        }
    }

    static void delete_client(Client* c) {
        c->~Client();
        free(c);
    }

    Transactions& stream(unsigned peer) {
        return peer ? master : line.terminal;
    }

    bool drain() {
        uint8_t bytes[TU_TERMINAL_TRANSFER];
        auto& terminal = line.terminal;
        while (const auto count = terminal.output(bytes, sizeof(bytes))) {
            size_t accepted = 0;
            while (accepted < count && master.input(bytes[accepted]).result == Result::accepted)
                ++accepted;
            if (!terminal.consume_output(accepted))
                return false;
            if (accepted != count)
                break;
        }
        return true;
    }

    unsigned ready() const {
        return (line.terminal.readable() ? TU_POLLIN : 0) |
               (line.terminal.output_writable() ? TU_POLLOUT : 0) |
               ((master.readable() ? TU_POLLIN : 0) << 4) |
               ((line.terminal.input_writable() ? TU_POLLOUT : 0) << 4);
    }

    bool publish() {
        const auto state = ready();
        const auto settings = line.exported();
        if (!publication.update(*watch, *status, state, settings.c_lflag))
            return true;
        tunix_terminal_message m{};
        m.terminal = identity;
        m.readable = state;
        m.settings = settings;
        if (tunix_terminal_service(TU_TERMINAL_REPLY, &m) < 0)
            return false;
        return true;
    }

    long write(unsigned peer, const uint8_t* bytes, unsigned count) {
        if (!peer) {
            const auto written = line.terminal.write(bytes, count);
            return written || !count ? long(written) : -TU_EAGAIN;
        }
        unsigned done = 0;
        for (; done < count; ++done) {
            const auto input = line.terminal.input(bytes[done]);
            if (input.result != Result::accepted)
                break;
            if (input.signal != Signal::none) {
                if (!line.terminal.settings().no_flush)
                    master.flush_input(); // The virtual driver's pending slave output.
                tunix_terminal_message signal{};
                signal.terminal = identity;
                signal.argument = input.signal == Signal::interrupt ? TU_SIGINT
                                  : input.signal == Signal::quit    ? TU_SIGQUIT
                                                                    : TU_SIGTSTP;
                if (tunix_terminal_service(TU_TERMINAL_SIGNAL, &signal))
                    _exit(12);
            }
            if (!drain())
                _exit(13);
        }
        return done || !count ? long(done) : -TU_EAGAIN;
    }

    long attach(const tunix_terminal_message& m) {
        if (!m.token || m.size != sizeof(tunix_terminal_attachment) || m.peer > 1)
            return -TU_EINVAL;
        for (auto* c = clients; c; c = c->next)
            if (c->identity == m.token)
                return -TU_EINVAL;
        tunix_terminal_attachment mapping;
        memcpy(&mapping, m.data, sizeof(mapping));
        if (!mapping.control || !mapping.request || !mapping.response ||
            ((mapping.control | mapping.request | mapping.response) & 4095))
            return -TU_EINVAL;
        auto* client = static_cast<Client*>(malloc(sizeof(Client)));
        if (!client)
            return -TU_ENOMEM;
        new (client) Client{};
        client->identity = m.token;
        client->peer = m.peer;
        client->control = reinterpret_cast<const tunix_terminal_control_page*>(mapping.control);
        client->request = reinterpret_cast<const tunix_terminal_request_page*>(mapping.request);
        client->response = reinterpret_cast<tunix_terminal_response_page*>(mapping.response);
        client->next = clients;
        clients = client;
        ++client_count;
        return 0;
    }

    void detach(uint64_t identity) {
        for (auto** link = &clients; *link; link = &(*link)->next)
            if ((*link)->identity == identity) {
                auto* old = *link;
                stream(old->peer).detach(old->identity);
                *link = old->next;
                if (cursor == old)
                    cursor = old->next ? old->next : clients;
                --client_count;
                delete_client(old);
                return;
            }
    }

    void request(tunix_terminal_message& m) {
        m.result = 0;
        auto& terminal = stream(m.peer);
        switch (m.operation) {
        case TU_TERMINAL_ATTACH:
            m.result = attach(m);
            break;
        case TU_TERMINAL_DETACH:
            detach(m.token);
            break;
        case TU_TERMINAL_READ: {
            const auto read = terminal.begin_read(1, m.size);
            if (read.status != Transactions::Status::ready)
                m.result = -TU_EAGAIN;
            else {
                m.size = read.bytes;
                m.token = read.id;
                m.argument = read.idle;
                memcpy(m.data, read.data, read.bytes);
                m.result = read.bytes;
            }
            break;
        }
        case TU_TERMINAL_ACK:
            if (!terminal.finish_read(1, m.token, m.argument != 0))
                m.result = -TU_EINVAL;
            break;
        case TU_TERMINAL_WRITE:
            m.result = write(m.peer, m.data, m.size);
            break;
        case TU_TERMINAL_GET:
            break; // Settings exported with every reply.
        case TU_TERMINAL_SET:
            if (!line.configure(m.settings, m.argument == TU_TCSETSF))
                m.result = -TU_EINVAL;
            break;
        case TU_TERMINAL_FLUSH:
            if (m.argument > TU_TCIOFLUSH)
                m.result = -TU_EINVAL;
            else {
                // Input/output directions are relative to the calling end.
                // Master input is slave output, while master output feeds the
                // slave discipline. Termios settings still describe the slave.
                if (m.argument != (m.peer ? TU_TCIFLUSH : TU_TCOFLUSH))
                    line.terminal.flush_input();
                if (m.argument != (m.peer ? TU_TCOFLUSH : TU_TCIFLUSH)) {
                    line.terminal.flush_output();
                    master.flush_input();
                }
            }
            break;
        case TU_TERMINAL_SIZE:
            memcpy(m.data, &size, sizeof(size));
            m.size = sizeof(size);
            break;
        case TU_TERMINAL_RESIZE:
            if (m.size != sizeof(size))
                m.result = -TU_EINVAL;
            else {
                m.argument = memcmp(&size, m.data, sizeof(size)) != 0;
                memcpy(&size, m.data, sizeof(size));
            }
            break;
        case TU_TERMINAL_DRAIN:
            // PTYs have no physical transmitter: admission into the master's queue
            // is the output boundary. Do not invent a disk-like durable drain.
            break;
        case TU_TERMINAL_RESET:
            line.configure(Line{}.exported(), true);
            break;
        default:
            m.result = -TU_EINVAL;
            break;
        }
    }

    bool direct_work(bool& progress, unsigned& budget) {
        // Rotate both endpoint and client cursors. A busy PTY cannot monopolize
        // its owner or delay copied control requests behind an unbounded scan.
        unsigned batch = 8;
        for (unsigned visited = 0; visited < client_count && budget && batch; ++visited) {
            auto* client = cursor ? cursor : clients;
            cursor = client->next ? client->next : clients;
            auto& terminal = stream(client->peer);
            if (client->token && now() >= client->deadline) {
                terminal.detach(client->identity);
                client->token = 0;
                progress = true;
            }
            if (!__atomic_load_n(&client->control->open, __ATOMIC_ACQUIRE))
                continue;
            const auto sequence = __atomic_load_n(&client->request->sequence, __ATOMIC_ACQUIRE);
            if (!sequence || sequence <= client->seen)
                continue;
            const auto operation = __atomic_load_n(&client->request->operation, __ATOMIC_RELAXED);
            const auto size = __atomic_load_n(&client->request->size, __ATOMIC_RELAXED);
            uint8_t bytes[TU_TERMINAL_TRANSFER];
            if (size <= sizeof(bytes))
                memcpy(bytes, client->request->data, size);
            const auto token = __atomic_load_n(&client->request->token, __ATOMIC_RELAXED);
            const auto delivered = __atomic_load_n(&client->request->argument, __ATOMIC_RELAXED);
            if (__atomic_load_n(&client->request->sequence, __ATOMIC_ACQUIRE) != sequence)
                continue;
            client->seen = sequence;
            --budget;
            --batch;
            progress = true;
            long result = -TU_EINVAL;
            client->response->token = client->response->argument = 0;
            if (operation == TU_TERMINAL_WRITE && size <= sizeof(bytes) &&
                (client->control->rights & TU_RIGHT_WRITE))
                result = write(client->peer, bytes, size);
            else if (operation == TU_TERMINAL_READ && size <= sizeof(bytes) &&
                     (client->control->rights & TU_RIGHT_READ)) {
                const auto read = terminal.begin_read(client->identity, size);
                if (read.status != Transactions::Status::ready)
                    result = -TU_EAGAIN;
                else if (!terminal.expose_read(client->identity, read.id))
                    return false;
                else {
                    client->token = read.id;
                    client->deadline = now() + 5000000000ull;
                    client->response->token = read.id;
                    client->response->argument = read.idle;
                    memcpy(client->response->data, read.data, read.bytes);
                    result = read.bytes;
                }
            } else if (operation == TU_TERMINAL_ACK && delivered <= 1 && client->token == token &&
                       terminal.finish_read(client->identity, token, delivered != 0)) {
                client->token = 0;
                result = 0;
            }
            // Readiness must precede the client's completion, especially before
            // it closes the last slave and the master observes its drain boundary.
            if (!drain() || !publish())
                return false;
            client->response->result = result;
            client->response->size = result > 0 ? unsigned(result) : 0;
            __atomic_store_n(&client->response->sequence, sequence, __ATOMIC_RELEASE);
            if (__atomic_load_n(&client->control->waiter, __ATOMIC_ACQUIRE)) {
                tunix_terminal_message wake{};
                if (tunix_terminal_service(TU_TERMINAL_WAKE, &wake) < 0)
                    return false;
            }
        }
        return drain() && publish();
    }
};

struct Owner {
    unsigned lane = 0;
    tunix::internal::ObjectIndex endpoints;
    Endpoint* direct = nullptr;
    Endpoint* cursor = nullptr;
    size_t direct_count = 0;

    Endpoint* find(uint64_t identity) const {
        auto* node = endpoints.find(identity);
        return node ? static_cast<Endpoint*>(node->object) : nullptr;
    }

    void add_direct(Endpoint& endpoint) {
        endpoint.direct_next = direct;
        if (direct)
            direct->direct_previous = &endpoint;
        direct = &endpoint;
        ++direct_count;
    }

    void remove_direct(Endpoint& endpoint) {
        if (endpoint.direct_previous)
            endpoint.direct_previous->direct_next = endpoint.direct_next;
        else
            direct = endpoint.direct_next;
        if (endpoint.direct_next)
            endpoint.direct_next->direct_previous = endpoint.direct_previous;
        if (cursor == &endpoint)
            cursor = endpoint.direct_next ? endpoint.direct_next : direct;
        endpoint.direct_next = endpoint.direct_previous = nullptr;
        --direct_count;
    }
};

Owner owners[TU_TERMINAL_PTY_LANES]{};

void* worker(void* pointer) {
    auto& owner = *static_cast<Owner*>(pointer);
    unsigned idle = 0;
    for (;;) {
        bool progress = false;
        const bool has_clients = owner.direct != nullptr;
        unsigned budget = 64;
        for (size_t visited = 0; visited < owner.direct_count && budget; ++visited) {
            auto* e = owner.cursor ? owner.cursor : owner.direct;
            owner.cursor = e->direct_next ? e->direct_next : owner.direct;
            if (!e->direct_work(progress, budget))
                _exit(14);
        }
        if (progress)
            idle = 0;
        tunix_terminal_message m{};
        m.argument = owner.lane;
        auto operation = has_clients ? TU_TERMINAL_PTY_NOWAIT : TU_TERMINAL_PTY_BLOCK;
        const bool parking = has_clients && idle >= 64 && !progress;
        if (parking) {
            // Arm before the final sequence check. A publication racing that check
            // either gets scanned here or latches its lane wake through binding WAIT.
            bool legacy = false, pending = false;
            for (auto* e = owner.direct; e; e = e->direct_next)
                for (auto* c = e->clients; c; c = c->next) {
                    if (c->token && (!m.token || c->deadline < m.token))
                        m.token = c->deadline;
                    if (!__atomic_load_n(&c->control->open, __ATOMIC_ACQUIRE))
                        continue;
                    if (!__atomic_load_n(&c->request->wake_capable, __ATOMIC_ACQUIRE))
                        legacy = true;
                    else
                        __atomic_store_n(&c->response->owner_armed, 1u, __ATOMIC_SEQ_CST);
                    pending |= __atomic_load_n(&c->request->sequence, __ATOMIC_ACQUIRE) > c->seen;
                }
            if (!pending)
                operation = legacy ? TU_TERMINAL_PTY_NEXT : TU_TERMINAL_PTY_BLOCK;
        }
        const long fetched = tunix_terminal_service(operation, &m);
        if (parking)
            for (auto* e = owner.direct; e; e = e->direct_next)
                for (auto* c = e->clients; c; c = c->next)
                    __atomic_store_n(&c->response->owner_armed, 0u, __ATOMIC_RELEASE);
        if (fetched < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                if (progress)
                    idle = 0;
                else if (idle < 64)
                    ++idle;
                // Same pthread wait backend as other services, never a CPU pin.
                bool waited = false;
                for (auto* e = owner.direct; e && !waited; e = e->direct_next)
                    if (auto* c = e->clients) {
                        auto* word = const_cast<uint32_t*>(&c->request->sequence);
                        tunix::sync::brief_wait(word, __atomic_load_n(word, __ATOMIC_ACQUIRE));
                        waited = true;
                    }
                continue;
            }
            _exit(15);
        }
        idle = 0;
        auto* endpoint = owner.find(m.terminal);
        m.result = 0;
        if (m.operation == TU_TERMINAL_CREATE) {
            tunix_pty_records records{};
            if (m.size == sizeof(records))
                memcpy(&records, m.data, sizeof(records));
            auto* watch = reinterpret_cast<const tunix_pty_watch*>(records.watch);
            auto* status = reinterpret_cast<tunix_pty_status*>(records.status);
            if (!watch || !status || records.watch % alignof(tunix_pty_watch) ||
                records.status % alignof(tunix_pty_status) ||
                __atomic_load_n(&watch->identity, __ATOMIC_ACQUIRE) != m.terminal)
                m.result = -TU_EINVAL;
            else if (endpoint)
                m.result = -TU_EEXIST;
            else {
                void* storage = malloc(sizeof(Endpoint));
                if (!storage)
                    m.result = -TU_ENOMEM;
                else {
                    endpoint = new (storage) Endpoint{};
                    endpoint->identity = m.terminal;
                    endpoint->watch = watch;
                    endpoint->status = status;
                    if (!owner.endpoints.insert(endpoint->index, endpoint->identity, endpoint))
                        _exit(19);
                }
            }
        } else if (m.operation == TU_TERMINAL_DESTROY) {
            if (endpoint) {
                if (endpoint->client_count)
                    owner.remove_direct(*endpoint);
                if (!owner.endpoints.remove(endpoint->index))
                    _exit(19);
                endpoint->~Endpoint();
                free(endpoint);
                endpoint = nullptr;
            }
        } else if (m.operation != TU_TERMINAL_DIRECT_POLL) {
            if (!endpoint)
                m.result = -TU_EIO;
            else {
                const bool had_clients = endpoint->client_count != 0;
                endpoint->request(m);
                if (had_clients && !endpoint->client_count)
                    owner.remove_direct(*endpoint);
                else if (!had_clients && endpoint->client_count)
                    owner.add_direct(*endpoint);
            }
        }
        if (endpoint) {
            if (!endpoint->drain())
                _exit(16);
            if (!endpoint->publish())
                _exit(18);
            m.readable = endpoint->ready();
            m.settings = endpoint->line.exported();
        }
        if (tunix_terminal_service(TU_TERMINAL_REPLY, &m) < 0)
            _exit(17);
    }
}
}

bool start_pty_workers() {
    for (unsigned i = 0; i < TU_TERMINAL_PTY_LANES; ++i) {
        owners[i].lane = i + 1;
        pthread_t thread{};
        if (pthread_create(&thread, nullptr, worker, &owners[i]))
            return false;
        if (pthread_detach(thread))
            return false;
    }
    return tunix_terminal_service(TU_TERMINAL_PTY_REGISTER, nullptr) == 0;
}
}
