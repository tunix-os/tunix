#include "runtime.hpp"
#include <tunix/ipc.h>
#include <sys/socket.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <new>

namespace service_reference {
namespace {

void require(bool condition) {
    if (!condition) {
        _exit(125);
    }
}

void fire(const Config& config, Gate gate, Identity identity = {}, Key key = {}) {
#if TUNIX_SELF_TESTS
    if (config.gate) {
        config.gate(config.gate_context, gate, identity, key);
    }
#else
    (void)config;
    (void)gate;
    (void)identity;
    (void)key;
#endif
}

int milliseconds_left(uint64_t deadline) {
    const uint64_t now = monotonic_ns();
    if (now >= deadline) {
        return 0;
    }
    const uint64_t milliseconds = (deadline - now + 999999) / 1000000;
    return milliseconds > INT32_MAX ? INT32_MAX : int(milliseconds);
}

bool wait_ready(int fd, short events, uint64_t deadline) {
    for (;;) {
        const int timeout = milliseconds_left(deadline);
        if (!timeout) {
            errno = ETIMEDOUT;
            return false;
        }
        pollfd event{fd, events, 0};
        const int result = poll(&event, 1, timeout);
        if (result > 0) {
            // The caller drains queued records even when HUP accompanies readiness.
            return true;
        }
        if (result < 0 && errno != EINTR) {
            return false;
        }
    }
}

enum class SetupPhase { hello, offer, ready, active };

struct Payload {
    uint8_t input[max_inline];
    uint8_t output[max_inline];
};

struct Connection {
    int fd{-1};
    SetupPhase setup{SetupPhase::hello};
    Identity identity{};
    uint64_t setup_deadline{};
    uint32_t slots{};
    uint32_t bytes{};
    unsigned next_job{};
    unsigned next_response{};
    bool rejecting{};
    Record rejection{};
    alignas(Ledger) uint8_t storage[sizeof(Ledger)];
    Ledger* ledger{};
    Payload payload[max_slots];
};

struct Server {
    explicit Server(const Config& settings) : config(settings), budget(settings.budget) {}

    Config config;
    Budget budget;
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t work = PTHREAD_COND_INITIALIZER;
    Connection connections[connection_limit];
    int notification[2]{-1, -1};
    bool stopping{};
    unsigned next_connection{};
    unsigned next_dispatch{};
    uint64_t next_identity{1};
    Statistics statistics{};

    void lock() {
        require(!pthread_mutex_lock(&mutex));
    }

    void unlock() {
        require(!pthread_mutex_unlock(&mutex));
    }

    void notify() {
        const uint8_t byte = 1;
        ssize_t result;
        do {
            result = write(notification[1], &byte, 1);
        } while (result < 0 && errno == EINTR);
        if (result < 0 && errno == EAGAIN) {
            lock();
            ++statistics.notification_full;
            unlock();
            return; // A readable byte already covers a scan of published state.
        }
        require(result == 1);
    }

    void disconnect(Connection& c) {
        const int fd = c.fd;
        lock();
        c.fd = -1;
        if (c.ledger) {
            c.ledger->disconnect();
        }
        if (fd >= 0) {
            ++statistics.disconnected;
        }
        unlock();
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
            close(fd);
        }
    }

    // Called under mutex. Fixed payload storage has no independent references;
    // an executing phase is its worker pin. Never reuse that connection early.
    void reap() {
        for (auto& c : connections) {
            if (c.fd >= 0 || !c.ledger) {
                continue;
            }
            bool executing = false;
            for (unsigned slot = 0; slot < c.slots; ++slot) {
                const Entry& e = *c.ledger->entry(slot);
                if (e.phase == Phase::executing) {
                    executing = true;
                } else if (e.phase != Phase::free && e.phase != Phase::exhausted) {
                    require(c.ledger->discard(e.submission.key) == Result::ok);
                }
            }
            if (!executing) {
                c.ledger->~Ledger();
                c.ledger = nullptr;
            }
        }
    }

    bool pending(const Connection& c) {
        if (c.setup == SetupPhase::offer || c.rejecting) {
            return true;
        }
        if (c.setup != SetupPhase::active) {
            return false;
        }
        for (unsigned slot = 0; slot < c.slots; ++slot) {
            const Entry& e = *c.ledger->entry(slot);
            if (e.phase == Phase::queued || e.phase == Phase::executing ||
                e.phase == Phase::terminal) {
                if (!e.acknowledged || e.phase == Phase::terminal) {
                    return true;
                }
            }
        }
        return false;
    }
};

void* worker(void* pointer) {
    auto& server = *static_cast<Server*>(pointer);
#if TUNIX_SELF_TESTS
    tunix_sync_stats sample{};
    tunix_sync_get_stats(&sample, 1);
#endif
    for (;;) {
        server.lock();
        Connection* selected = nullptr;
        Record request{};
        Result claimed = Result::wrong_state;
        while (!server.stopping && !selected) {
            for (unsigned i = 0; i < connection_limit && !selected; ++i) {
                auto& c = server.connections[(server.next_connection + i) % connection_limit];
                if (!c.ledger || c.ledger->closed()) {
                    continue;
                }
                for (unsigned j = 0; j < c.slots; ++j) {
                    const unsigned slot = (c.next_job + j) % c.slots;
                    const Entry& e = *c.ledger->entry(slot);
                    if (e.phase != Phase::queued) {
                        continue;
                    }
                    request = e.submission;
                    claimed = c.ledger->claim(request.key, monotonic_ns());
                    require(claimed == Result::ok || claimed == Result::ignored);
                    c.next_job = (slot + 1) % c.slots;
                    server.next_connection = (server.next_connection + i + 1) % connection_limit;
                    selected = &c;
                    break;
                }
            }
            if (!selected) {
                require(!pthread_cond_wait(&server.work, &server.mutex));
            }
        }
        if (server.stopping) {
#if TUNIX_SELF_TESTS
            tunix_sync_get_stats(&sample, 0);
            server.statistics.worker_waits.waits += sample.waits;
            server.statistics.worker_waits.wakes += sample.wakes;
            server.statistics.worker_waits.hardware_attempts += sample.hardware_attempts;
            server.statistics.worker_waits.pauses += sample.pauses;
#endif
            server.unlock();
            return nullptr;
        }
        if (claimed == Result::ignored) {
            ++server.statistics.expired;
            server.unlock();
            server.notify();
            continue;
        }
        server.unlock();
        fire(server.config, Gate::claimed, request.identity, request.key);

        auto& payload = selected->payload[request.key.slot];
        uint32_t output_size = request.input_size;
        if (request.code == uint32_t(Operation::transform)) {
            for (uint32_t i = 0; i < request.input_size; ++i) {
                payload.output[i] = payload.input[i] ^ 0x5a;
            }
        } else {
            // Serialized service-local commit; no durability or replay guarantee.
            server.lock();
            const uint64_t value = ++server.statistics.counter;
            server.unlock();
            for (unsigned i = 0; i < 8; ++i) {
                payload.output[i] = uint8_t(value >> (8 * i));
            }
            output_size = 8;
        }
        fire(server.config, Gate::committed, request.identity, request.key);
        server.lock();
        require(selected->ledger->finish(request.key, Outcome::done, output_size) == Result::ok);
        ++server.statistics.completed;
        server.unlock();
        // No connection/payload access after publishing terminal state.
        server.notify();
        fire(server.config, Gate::published, request.identity, request.key);
    }
}

bool handle_record(Server& s, Connection& c, const uint8_t* bytes, size_t size) {
    if (c.setup != SetupPhase::active) {
        if (monotonic_ns() >= c.setup_deadline) {
            return false;
        }
        Setup setup{};
        if (!decode_setup(bytes, size, setup) || setup.identity.instance != s.config.instance) {
            return false;
        }
        if (c.setup == SetupPhase::hello && setup.kind == SetupKind::hello) {
            c.slots = setup.slots < s.config.slots ? setup.slots : s.config.slots;
            c.bytes = setup.payload_bytes;
            // Construct in private storage before publication. Workers skip this
            // connection while ledger is null; initialization may fault pages in.
            auto* prepared = new (c.storage) Ledger(s.budget, c.identity, c.slots, c.bytes);
            s.lock();
            c.ledger = prepared;
            s.unlock();
            c.setup = SetupPhase::offer;
            return true;
        }
        if (c.setup == SetupPhase::ready && setup.kind == SetupKind::ready &&
            setup.identity.connection == c.identity.connection && setup.slots == c.slots &&
            setup.payload_bytes == c.bytes) {
            c.setup = SetupPhase::active;
            return true;
        }
        return false;
    }
    Record request{};
    if (!decode_record(bytes, size, c.identity, request)) {
        return false;
    }
    if (request.kind == Kind::submit) {
        if (!(request.flags & inline_flag) ||
            (request.code == uint32_t(Operation::transform) &&
             request.output_size < request.input_size) ||
            (request.code == uint32_t(Operation::counter) &&
             (request.input_size != 0 || request.output_size < 8))) {
            return false;
        }
        s.lock();
        const Result result = c.ledger->prepare(request);
        if (result == Result::rejected) {
            ++s.statistics.rejected;
        }
        s.unlock();
        if (result == Result::rejected) {
            c.rejection = {};
            c.rejection.kind = Kind::rejected;
            c.rejection.identity = c.identity;
            c.rejection.key = request.key;
            c.rejecting = true;
            return true;
        }
        if (result != Result::ok) {
            return false;
        }
        memcpy(c.payload[request.key.slot].input, bytes + wire_size, request.input_size);
        s.lock();
        require(c.ledger->accept(request.key) == Result::ok);
        ++s.statistics.accepted;
        const uint64_t used = s.budget.usage().requests;
        if (used > s.statistics.peak_requests) {
            s.statistics.peak_requests = used;
        }
        s.unlock();
        require(!pthread_cond_broadcast(&s.work));
        fire(s.config, Gate::accepted, request.identity, request.key);
        return true;
    }
    s.lock();
    Result result = Result::protocol_error;
    if (request.kind == Kind::cancel) {
        result = c.ledger->cancel(request.key);
        if (result == Result::ok) {
            ++s.statistics.cancelled;
        }
    } else if (request.kind == Kind::release) {
        result = c.ledger->release(request.key);
    }
    const bool exhausted = c.ledger->closed();
    s.unlock();
    return !exhausted && (result == Result::ok || result == Result::ignored);
}

void receive_batch(Server& s, Connection& c) {
    uint8_t bytes[wire_size + max_inline];
    for (unsigned i = 0; i < dispatch_batch && !c.rejecting && c.setup != SetupPhase::offer; ++i) {
        const ssize_t count = receive_copied(c.fd, bytes, sizeof(bytes));
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
            return;
        }
        if (count <= 0 || !handle_record(s, c, bytes, size_t(count))) {
            s.disconnect(c);
            return;
        }
    }
}

void send_batch(Server& s, Connection& c, bool writable) {
    uint8_t bytes[wire_size + max_inline];
    for (unsigned sent = 0; sent < dispatch_batch; ++sent) {
        size_t size = wire_size;
        Record response{};
        bool rejection = c.rejecting;
        if (c.setup == SetupPhase::offer) {
            require(encode_setup({SetupKind::offer, c.identity, c.slots, c.bytes}, bytes,
                                 sizeof(bytes)));
            size = setup_size;
        } else if (rejection) {
            response = c.rejection;
        } else {
            s.lock();
            bool found = false;
            if (c.setup == SetupPhase::active) {
                for (unsigned i = 0; i < c.slots; ++i) {
                    const unsigned slot = (c.next_response + i) % c.slots;
                    const Entry& e = *c.ledger->entry(slot);
                    if (e.phase == Phase::free || e.phase == Phase::preparing ||
                        e.phase == Phase::exhausted || e.phase == Phase::delivered ||
                        (e.acknowledged && e.phase != Phase::terminal)) {
                        continue;
                    }
                    response.identity = c.identity;
                    response.key = e.submission.key;
                    response.kind = e.acknowledged ? Kind::terminal : Kind::accepted;
                    if (e.acknowledged) {
                        response.code = uint32_t(e.outcome);
                        response.output_size = response.inline_size = e.output_size;
                        response.flags = inline_flag;
                    }
                    c.next_response = (slot + 1) % c.slots;
                    found = true;
                    break;
                }
            }
            s.unlock();
            if (!found) {
                return;
            }
        }
        if (c.setup != SetupPhase::offer) {
            require(encode_header(response, bytes, sizeof(bytes)));
            if (response.inline_size) {
                memcpy(bytes + wire_size, c.payload[response.key.slot].output,
                       response.inline_size);
            }
            size += response.inline_size;
        }
        const ssize_t result = send(c.fd, bytes, size, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (result < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (errno == EAGAIN) {
                ++s.statistics.send_blocked;
                // Seqpacket POLLOUT guarantees room for a tiny record, not this
                // full reply. With one sender, first-send EAGAIN after POLLOUT
                // is a byte-capacity mismatch. Bound this peer instead of
                // repeatedly polling an already-writable descriptor.
                if (!sent && writable) {
                    s.disconnect(c);
                }
            }
            return;
        }
        if (result != ssize_t(size)) {
            s.disconnect(c);
            return;
        }
        if (c.setup == SetupPhase::offer) {
            c.setup = SetupPhase::ready;
        } else if (rejection) {
            c.rejecting = false;
        } else {
            s.lock();
            require((response.kind == Kind::accepted
                         ? c.ledger->acknowledge(response.key)
                         : c.ledger->deliver(response.key)) == Result::ok);
            s.unlock();
            if (response.kind == Kind::terminal) {
                fire(s.config, Gate::delivered, response.identity, response.key);
            }
        }
    }
}

int accept_batch(Server& s, int listener) {
    for (unsigned i = 0; i < dispatch_batch; ++i) {
        const int fd = tunix_service_accept(listener, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            return errno == EAGAIN || errno == EINTR ? 0 : errno;
        }
        ucred peer{};
        socklen_t size = sizeof(peer);
        const bool authorized = !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) &&
                                size == sizeof(peer) && peer.uid == s.config.allowed_uid;
        Connection* available = nullptr;
        for (auto& c : s.connections) {
            if (c.fd < 0 && !c.ledger) {
                available = &c;
                break;
            }
        }
        if (!authorized || !available || !s.next_identity) {
            close(fd);
            continue;
        }
        auto& c = *available;
        c.fd = fd;
        c.setup = SetupPhase::hello;
        c.identity = {s.config.instance, s.next_identity++};
        c.setup_deadline = monotonic_ns() + uint64_t(s.config.setup_timeout_ms) * 1000000;
        c.rejecting = false;
        c.next_job = c.next_response = 0;
    }
    return 0;
}

int dispatch(Server& s, int listener, int stop_fd) {
    for (;;) {
        uint8_t notifications[256];
        const ssize_t drained = read(s.notification[0], notifications, sizeof(notifications));
        if (drained < 0 && errno != EAGAIN && errno != EINTR) {
            return errno;
        }
        fire(s.config, Gate::drained);
        s.lock();
        s.reap();
        s.unlock();

        pollfd events[3 + connection_limit]{
            {listener, POLLIN, 0}, {stop_fd, POLLIN, 0}, {s.notification[0], POLLIN, 0}};
        int timeout = -1;
        for (unsigned i = 0; i < connection_limit; ++i) {
            auto& c = s.connections[i];
            if (c.fd >= 0 && c.setup != SetupPhase::active) {
                const int left = milliseconds_left(c.setup_deadline);
                if (!left) {
                    s.disconnect(c);
                } else if (timeout < 0 || left < timeout) {
                    timeout = left;
                }
            }
            short mask = c.rejecting || c.setup == SetupPhase::offer ? 0 : POLLIN;
            s.lock();
            if (c.fd >= 0 && s.pending(c)) {
                mask |= POLLOUT;
            }
            s.unlock();
            events[3 + i] = {c.fd, mask, 0};
        }
        fire(s.config, Gate::before_poll);
        const int result = poll(events, 3 + connection_limit, timeout);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno;
        }
        if (events[1].revents) {
            return 0;
        }
        if (events[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return EIO;
        }
        // Rotate control batches independently from the workers' job rotation.
        for (unsigned i = 0; i < connection_limit; ++i) {
            const unsigned index = (s.next_dispatch + i) % connection_limit;
            auto& c = s.connections[index];
            if (c.fd < 0) {
                continue;
            }
            const short ready = events[3 + index].revents;
            if (ready & (POLLIN | POLLHUP)) {
                receive_batch(s, c);
            }
            if (c.fd >= 0 && (ready & (POLLERR | POLLNVAL))) {
                s.disconnect(c);
            }
            if (c.fd >= 0) {
                send_batch(s, c, ready & POLLOUT);
            }
        }
        s.next_dispatch = (s.next_dispatch + 1) % connection_limit;
        if (events[0].revents & POLLIN) {
            const int error = accept_batch(s, listener);
            if (error) {
                return error;
            }
        }
    }
}

}

uint64_t monotonic_ns() {
    timespec time{};
    require(!clock_gettime(CLOCK_MONOTONIC, &time));
    return uint64_t(time.tv_sec) * 1000000000 + uint64_t(time.tv_nsec);
}

ssize_t receive_copied(int fd, void* bytes, size_t capacity) {
    iovec vector{bytes, capacity};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    const ssize_t result = recvmsg(fd, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (result >= 0 && (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
        errno = EINVAL;
        return -1;
    }
    return result;
}

int run_copied_service(int listener, int stop_fd, const Config& config, Statistics& statistics) {
    statistics = {};
    if (listener < 0 || stop_fd < 0 || listener == stop_fd || !config.instance || !config.workers ||
        config.workers > worker_limit || !config.slots || config.slots > max_slots ||
        !config.setup_timeout_ms || config.setup_timeout_ms > 60000) {
        if (listener >= 0) {
            close(listener);
        }
        return EINVAL;
    }
    const int listener_flags = fcntl(listener, F_GETFL);
    if (listener_flags < 0 || !(listener_flags & O_NONBLOCK)) {
        const int error = listener_flags < 0 ? errno : EINVAL;
        close(listener);
        return error;
    }
    void* allocation = malloc(sizeof(Server));
    if (!allocation) {
        close(listener);
        return ENOMEM;
    }
    auto& s = *new (allocation) Server(config);
    pthread_t workers[worker_limit];
    unsigned started = 0;
    int error = 0;
    if (pipe2(s.notification, O_NONBLOCK | O_CLOEXEC)) {
        error = errno;
    } else {
        for (; started < config.workers; ++started) {
            error = pthread_create(&workers[started], nullptr, worker, &s);
            if (error) {
                break;
            }
        }
        if (!error) {
#if TUNIX_SELF_TESTS
            tunix_sync_get_stats(&s.statistics.dispatcher_waits, 1);
#endif
            error = dispatch(s, listener, stop_fd);
#if TUNIX_SELF_TESTS
            tunix_sync_get_stats(&s.statistics.dispatcher_waits, 0);
#endif
        }
    }
    close(listener);
    for (auto& c : s.connections) {
        s.disconnect(c);
    }
    s.lock();
    s.stopping = true;
    s.reap();
    s.unlock();
    fire(config, Gate::stopping);
    require(!pthread_cond_broadcast(&s.work));
    for (unsigned i = 0; i < started; ++i) {
        require(!pthread_join(workers[i], nullptr));
    }
    s.lock();
    s.reap();
    s.statistics.remaining = s.budget.usage();
    s.statistics.workers_started = started;
    statistics = s.statistics;
    s.unlock();
    require(!statistics.remaining.requests && !statistics.remaining.bytes &&
            !statistics.remaining.responses);
    for (int fd : s.notification) {
        if (fd >= 0) {
            close(fd);
        }
    }
    require(!pthread_cond_destroy(&s.work));
    require(!pthread_mutex_destroy(&s.mutex));
    s.~Server();
    free(allocation);
    return error;
}

int connect_copied(int scope, const char* name, uint64_t instance, pid_t server, Session& session,
                   unsigned timeout_ms) {
    if (!instance || server <= 0 || !timeout_ms || timeout_ms > 60000) {
        errno = EINVAL;
        return -1;
    }
    const uint64_t deadline = monotonic_ns() + uint64_t(timeout_ms) * 1000000;
    const int fd = tunix_service_connect(scope, name, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    auto fail = [&](int error) {
        close(fd);
        errno = error;
        return -1;
    };
    ucred peer{};
    socklen_t peer_size = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) || peer_size != sizeof(peer) ||
        peer.pid != server || peer.uid != geteuid()) {
        return fail(EPERM);
    }
    uint8_t bytes[setup_size];
    Setup setup{SetupKind::hello, {instance, 0}, max_slots, max_inline};
    for (unsigned phase = 0; phase < 3; ++phase) {
        if (phase != 1) {
            require(encode_setup(setup, bytes, sizeof(bytes)));
        }
        for (;;) {
            if (!milliseconds_left(deadline)) {
                return fail(ETIMEDOUT);
            }
            const ssize_t result =
                phase == 1 ? receive_copied(fd, bytes, sizeof(bytes))
                           : send(fd, bytes, sizeof(bytes), MSG_DONTWAIT | MSG_NOSIGNAL);
            if (result == sizeof(bytes)) {
                break;
            }
            if (result >= 0) {
                return fail(EINVAL);
            }
            if (errno != EAGAIN && errno != EINTR) {
                return fail(errno);
            }
            if (!wait_ready(fd, phase == 1 ? POLLIN : POLLOUT, deadline)) {
                return fail(errno);
            }
        }
        if (phase == 1) {
            if (!decode_setup(bytes, sizeof(bytes), setup) || setup.kind != SetupKind::offer ||
                setup.identity.instance != instance) {
                return fail(EINVAL);
            }
            setup.kind = SetupKind::ready;
        }
    }
    session = {setup.identity, setup.slots, setup.payload_bytes};
    return fd;
}

}
