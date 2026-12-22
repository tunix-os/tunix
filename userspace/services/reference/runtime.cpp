// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../completion_notification.hpp"
#include "runtime.hpp"
#include "client.hpp"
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
    Transport transport{Transport::copied};
    SharedPool pool;
    uint8_t* snapshot{};
#if TUNIX_PERF_TESTS
    // Written at acceptance under the ledger lock, preserved across unpublished
    // retries, and overwritten only on a newly accepted slot incarnation.
    uint64_t accepted_ns[max_slots]{};
    bool all_busy[max_slots]{};
#endif
};

// Dispatcher-owned continuations. An executing ledger pins the connection and
// input/output backing until the downstream result has been copied and released.
// No worker or downstream peer receives a pointer into this table.
struct Continuation {
    Connection* connection{};
    Record request{};
    RequestToken token{};
    bool prepared{};
    Outcome outcome{Outcome::failed};
    uint32_t size{};
#if TUNIX_PERF_TESTS
    uint64_t submitted_ns{}, observed_ns{};
    bool measured{true};
#endif
};

struct Server {
    explicit Server(const Config& settings) : config(settings), budget(settings.budget) {}

    Config config;
    Budget budget;
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t work = PTHREAD_COND_INITIALIZER;
    Connection connections[connection_limit];
    tunix::service::CompletionNotification notification;
    bool stopping{};
    unsigned next_connection{};
    unsigned next_dispatch{};
    uint64_t next_identity{1};
    Statistics statistics{};
#if TUNIX_PERF_TESTS
    unsigned executing = 0;
#endif
    Continuation continuations[max_slots]{};
    unsigned dependencies{};
    unsigned next_dependency{};
    bool dependency_blocked{}, dependency_rescan{};

    void lock() {
        require(!pthread_mutex_lock(&mutex));
    }

    void unlock() {
        require(!pthread_mutex_unlock(&mutex));
    }

    void notify() {
#if TUNIX_SELF_TESTS
        if (config.before_notify) {
            config.before_notify(config.gate_context, notification.writer());
        }
#endif
        bool saturated;
        require(!notification.publish(saturated));
        if (saturated) {
            lock();
            ++statistics.notification_full;
            unlock();
        }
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
            fire(config, Gate::disconnected, c.identity);
        }
    }

    // Called under mutex. Executing entries pin payloads, shared mappings and
    // private snapshots. Remove the ledger only after their final access.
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

    // Dispatcher only, outside the private lock. A null ledger proves that no
    // worker can still access these mappings or snapshots.
    void reclaim() {
        for (auto& c : connections) {
            if (c.fd < 0 && !c.ledger) {
                c.pool.reset();
                free(c.snapshot);
                c.snapshot = nullptr;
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

#if TUNIX_PERF_TESTS
// Scheduled guest time includes preemption/accounting effects; it is not host
// residency. Each participant snapshots itself before its ordinary work loop.
tunix_thread_stats execution_snapshot() {
    tunix_thread_stats result{};
    require(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_THREAD_STATS, uintptr_t(&result), 0, 0, 0, 0));
    return result;
}

void add_wakes(tunix_wake_stats& total) {
    tunix_wake_stats current{};
    require(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAKE_STATS, uintptr_t(&current), 0, 0, 0, 0));
    require(current.version == 1 && current.bytes == sizeof(current));
    total.version = 1;
    total.bytes = sizeof(total);
    total.wake_samples += current.wake_samples;
    total.wake_ns += current.wake_ns;
    if (current.wake_max_ns > total.wake_max_ns)
        total.wake_max_ns = current.wake_max_ns;
    total.runnable_samples += current.runnable_samples;
    total.runnable_ns += current.runnable_ns;
    if (current.runnable_max_ns > total.runnable_max_ns)
        total.runnable_max_ns = current.runnable_max_ns;
    total.clock_regressions += current.clock_regressions;
}

void add_execution(tunix_thread_stats& total, const tunix_thread_stats& before) {
    const auto after = execution_snapshot();
    total.scheduled_ns += after.scheduled_ns - before.scheduled_ns;
    total.dispatches += after.dispatches - before.dispatches;
    total.preemptions += after.preemptions - before.preemptions;
    total.migrations += after.migrations - before.migrations;
    total.parks += after.parks - before.parks;
}
#endif

void* worker(void* pointer) {
    auto& server = *static_cast<Server*>(pointer);
#if TUNIX_PERF_TESTS
    const auto execution_before = execution_snapshot();
#endif
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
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
                    if (server.config.transform_dependency &&
                        e.submission.code == uint32_t(Operation::transform))
                        continue; // Dispatcher owns dependent transforms, never a worker.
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
#if TUNIX_PERF_TESTS
            add_execution(server.statistics.worker_execution, execution_before);
            add_wakes(server.statistics.worker_wakes);
#endif
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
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
#if TUNIX_PERF_TESTS
        if (server.config.profile_worker_queue) {
            ++server.executing;
            const auto slot = request.key.slot;
            const auto accepted = selected->accepted_ns[slot];
            const auto claimed_at = monotonic_ns();
            tunix_wake_interval last{};
            require(
                !tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_LAST_WAKE, uintptr_t(&last), 0, 0, 0, 0));
            const auto begin = accepted > last.notification_ns ? accepted : last.notification_ns;
            const auto end = claimed_at < last.dispatch_ns ? claimed_at : last.dispatch_ns;
            ++server.statistics.worker_claims;
            server.statistics.workers_busy_at_accept += selected->all_busy[slot];
            server.statistics.worker_queue_ns += claimed_at - accepted;
            // Lower bound: earlier wakes of this same worker can overlap admission too.
            if (end > begin)
                server.statistics.worker_wake_overlap_ns += end - begin;
        }
#endif
        server.unlock();
        fire(server.config, Gate::claimed, request.identity, request.key);

        const bool shared = selected->transport == Transport::shared;
        const auto* input = shared ? selected->snapshot + size_t(request.key.slot) * selected->bytes
                                   : selected->payload[request.key.slot].input;
        auto* output = shared ? selected->pool.writable_output(request.key.slot)
                              : selected->payload[request.key.slot].output;
        uint32_t output_size = request.input_size;
        Outcome outcome = Outcome::done;
        if (request.code == uint32_t(Operation::transform)) {
            if (server.config.transform) {
                if (!server.config.transform(server.config.transform_context, input,
                                             request.input_size, output)) {
                    outcome = Outcome::failed;
                    output_size = 0;
                }
            } else {
                for (uint32_t i = 0; i < request.input_size; ++i) {
                    output[i] = input[i] ^ 0x5a;
                }
            }
        } else {
            // Serialized service-local commit; no durability or replay guarantee.
            server.lock();
            const uint64_t value = ++server.statistics.counter;
            server.unlock();
            for (unsigned i = 0; i < 8; ++i) {
                output[i] = uint8_t(value >> (8 * i));
            }
            output_size = 8;
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        fire(server.config, Gate::committed, request.identity, request.key);
        server.lock();
#if TUNIX_PERF_TESTS
        if (server.config.profile_worker_queue)
            --server.executing;
#endif
        require(selected->ledger->finish(request.key, outcome, output_size) == Result::ok);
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
            c.transport = setup.transport;
            if (c.transport == Transport::shared) {
                if (c.pool.create(c.slots, c.bytes)) {
                    return false;
                }
#if TUNIX_SELF_TESTS
                if (!s.config.fail_snapshot_allocation)
#endif
                {
                    c.snapshot = static_cast<uint8_t*>(malloc(size_t(c.slots) * c.bytes));
                }
                if (!c.snapshot) {
                    return false;
                }
            }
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
            setup.payload_bytes == c.bytes && setup.transport == c.transport) {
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
        const bool shared = c.transport == Transport::shared;
        if (bool(request.flags & inline_flag) == shared ||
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
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        auto* snapshot = shared ? c.snapshot + size_t(request.key.slot) * c.bytes
                                : c.payload[request.key.slot].input;
        const auto* input = shared ? c.pool.input(request.key.slot) : bytes + wire_size;
        memcpy(snapshot, input, request.input_size);
        s.lock();
        require(c.ledger->accept(request.key) == Result::ok);
#if TUNIX_PERF_TESTS
        c.accepted_ns[request.key.slot] = monotonic_ns();
        c.all_busy[request.key.slot] = s.executing == s.config.workers;
#endif
        ++s.statistics.accepted;
        const uint64_t used = s.budget.usage().requests;
        if (used > s.statistics.peak_requests) {
            s.statistics.peak_requests = used;
        }
        s.unlock();
        // One local admission creates one claim. Each worker rechecks every
        // connection before sleeping; shutdown separately wakes the whole pool.
        if (!s.config.transform_dependency || request.code != uint32_t(Operation::transform))
            require(!pthread_cond_signal(&s.work));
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
#if TUNIX_PERF_TESTS
        ++s.statistics.transport.receives;
        if (count > 0) {
            s.statistics.transport.received_bytes += uint64_t(count);
        }
#endif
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
            require(encode_setup({SetupKind::offer, c.identity, c.slots, c.bytes, c.transport},
                                 bytes, sizeof(bytes)));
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
                        response.output_size = e.output_size;
                        if (c.transport == Transport::copied) {
                            response.inline_size = e.output_size;
                            response.flags = inline_flag;
                        }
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
        __atomic_thread_fence(__ATOMIC_RELEASE);
        const ssize_t result =
            c.setup == SetupPhase::offer && c.transport == Transport::shared
                ? send_pool_offer(
                      c.fd, {SetupKind::offer, c.identity, c.slots, c.bytes, c.transport}, c.pool)
                : send(c.fd, bytes, size, MSG_DONTWAIT | MSG_NOSIGNAL);
#if TUNIX_PERF_TESTS
        ++s.statistics.transport.sends;
        if (result > 0) {
            s.statistics.transport.sent_bytes += uint64_t(result);
        }
#endif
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
            if (c.fd < 0 && !c.ledger && !c.pool.size() && !c.snapshot) {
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
        c.transport = Transport::copied;
        c.next_job = c.next_response = 0;
    }
    return 0;
}

// All dependency operations run on the dispatcher outside the ledger mutex.
// The client uses nonblocking copied control and owns its own private/attenuated
// payloads. Local queue locks never span downstream submission or completion.
void finish_dependency(Server& s, Continuation& item) {
#if TUNIX_PERF_TESTS
    // Teardown without an observed result is censored, not a fast completion.
    if (item.observed_ns) {
        const auto waited = item.observed_ns - item.submitted_ns;
        const auto retired = monotonic_ns() - item.observed_ns;
        ++s.statistics.dependency_samples;
        s.statistics.dependency_wait_ns += waited;
        s.statistics.dependency_retire_ns += retired;
        if (waited > s.statistics.dependency_wait_max_ns)
            s.statistics.dependency_wait_max_ns = waited;
        if (retired > s.statistics.dependency_retire_max_ns)
            s.statistics.dependency_retire_max_ns = retired;
    }
#endif
    s.lock();
    require(item.connection->ledger->finish(item.request.key, item.outcome, item.size) ==
            Result::ok);
    ++s.statistics.completed;
    s.unlock();
    item = {};
    --s.dependencies;
}

void abandon_dependency(Server& s) {
    s.config.transform_dependency->abandon();
    // Abandon can make earlier entries UNKNOWN after their scan. Reinspect once
    // without parking; this is bounded pending work, not an idle polling timer.
    s.dependency_rescan = true;
}

void pump_dependencies(Server& s, bool writable) {
    auto* dependency = s.config.transform_dependency;
    if (!dependency)
        return;
    s.dependency_blocked = s.dependency_rescan = false;
    // dispatch drains bounded replies before EOF and preserves known finals.
    // EINTR simply leaves the descriptor ready for the next event-loop pass.
    if (dependency->dispatch() && errno != EINTR)
        abandon_dependency(s);
    if (dependency->descriptor() >= 0 && dependency->idle() && !dependency->available())
        abandon_dependency(s); // Exhausted generations cannot be reused.

    for (auto& item : s.continuations) {
        if (!item.connection)
            continue;
        RequestResult result{};
        require(!dependency->inspect(item.token, result));
        if (result.state == RequestState::submitted || result.state == RequestState::accepted)
            continue;
        if (!item.prepared) {
#if TUNIX_PERF_TESTS
            // UNKNOWN is a loss observation, not a completed dependency sample.
            if (item.measured && result.state != RequestState::unknown)
                item.observed_ns = monotonic_ns();
#endif
            if (result.state == RequestState::unknown) {
                // Closing the upstream endpoint preserves uncertainty. Never
                // manufacture a no-effect failure for an ambiguous operation.
                ++s.statistics.dependency_unknown;
                s.disconnect(*item.connection);
            } else if (result.state == RequestState::terminal && result.outcome == Outcome::done) {
                require(result.size <= item.request.output_size);
                auto& c = *item.connection;
                auto* output = c.transport == Transport::shared
                                   ? c.pool.writable_output(item.request.key.slot)
                                   : c.payload[item.request.key.slot].output;
                memcpy(output, result.data, result.size);
                item.outcome = Outcome::done;
                item.size = result.size;
            }
            // Rejected/failed/expired downstream operations become FAILED, which
            // promises no rollback. Only unclaimed upstream work can be CANCELLED.
            item.prepared = true;
        }
        if (dependency->release(item.token)) {
            if (errno == EAGAIN && !writable) {
                s.dependency_blocked = true;
                continue; // Retain the exact result, token and output lease.
            }
            // POLLOUT may advertise too little space for even a control record.
            // Retire rather than busy-spin; copied known finals stay authoritative.
            abandon_dependency(s);
            require(!dependency->release(item.token));
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        finish_dependency(s, item);
    }

    // At most 32 queued entries are inspected per pass, rotating the first one.
    // Eight continuations are prepaid independently of local workers. Full
    // downstream slots leave accepted upstream entries queued and cancellable.
    const unsigned first = s.next_dependency;
    for (unsigned offset = 0; offset < connection_limit * max_slots; ++offset) {
        const unsigned index = (first + offset) % (connection_limit * max_slots);
        auto& c = s.connections[index / max_slots];
        const unsigned slot = index % max_slots;
        if (dependency->descriptor() >= 0 && !dependency->available())
            break;
        Continuation* free = nullptr;
        for (auto& item : s.continuations)
            if (!item.connection) {
                free = &item;
                break;
            }
        if (!free)
            break;
        s.lock();
        if (!c.ledger || c.ledger->closed() || slot >= c.slots ||
            c.ledger->entry(slot)->phase != Phase::queued ||
            c.ledger->entry(slot)->submission.code != uint32_t(Operation::transform)) {
            s.unlock();
            continue;
        }
        const auto request = c.ledger->entry(slot)->submission;
        const auto claimed = c.ledger->claim(request.key, monotonic_ns());
        require(claimed == Result::ok || claimed == Result::ignored);
        if (claimed == Result::ignored)
            ++s.statistics.expired;
        s.unlock();
        s.next_dependency = (index + 1) % (connection_limit * max_slots);
        if (claimed == Result::ignored)
            continue;
        const auto* input = c.transport == Transport::shared ? c.snapshot + size_t(slot) * c.bytes
                                                             : c.payload[slot].input;
        RequestToken token{};
#if TUNIX_PERF_TESTS
        const auto submission_begin = monotonic_ns();
#endif
        if (dependency->submit(Operation::transform, input, request.input_size, request.output_size,
                               token, request.start_deadline)) {
            const int error = errno;
            s.lock();
            if (error == EAGAIN) {
                // Only the client's definitive, unpublished EAGAIN permits this
                // transition. An ambiguous send returns a token instead.
                require(c.ledger->requeue_unstarted(request.key) == Result::ok);
            } else {
                require(c.ledger->finish(request.key, Outcome::failed, 0) == Result::ok);
                ++s.statistics.completed;
            }
            s.unlock();
            if (error == EAGAIN) {
                s.dependency_blocked = true;
                if (writable)
                    abandon_dependency(s);
                break;
            }
            continue;
        }
        *free = {&c, request, token};
#if TUNIX_PERF_TESTS
        free->submitted_ns = monotonic_ns();
        free->measured = request.key.request > s.config.timing_skip_requests;
        if (free->measured) {
            const auto queued = submission_begin - c.accepted_ns[slot];
            const auto publication = free->submitted_ns - submission_begin;
            ++s.statistics.dependency_queue_samples;
            s.statistics.dependency_queue_ns += queued;
            s.statistics.dependency_publish_ns += publication;
            if (queued > s.statistics.dependency_queue_max_ns)
                s.statistics.dependency_queue_max_ns = queued;
            if (publication > s.statistics.dependency_publish_max_ns)
                s.statistics.dependency_publish_max_ns = publication;
        }
#endif
        ++s.statistics.dependency_submitted;
        ++s.dependencies;
        if (s.dependencies > s.statistics.peak_dependencies)
            s.statistics.peak_dependencies = s.dependencies;
        fire(s.config, Gate::dependency_submitted, request.identity, request.key);
        // A submission may already be UNKNOWN following an ambiguous send.
        if (dependency->descriptor() < 0)
            s.dependency_rescan = true;
    }
}

void retire_dependencies(Server& s) {
    auto* dependency = s.config.transform_dependency;
    if (!dependency)
        return;
    dependency->abandon();
    for (auto& item : s.continuations) {
        if (!item.connection)
            continue;
        RequestResult result{};
        require(!dependency->inspect(item.token, result));
        if (result.state == RequestState::unknown)
            ++s.statistics.dependency_unknown;
        require(!dependency->release(item.token));
        // Upstream endpoints are already disconnected. This is local retirement,
        // not a delivered outcome, downstream cancellation or permission to replay.
        item.outcome = Outcome::failed;
        item.size = 0;
        finish_dependency(s, item);
    }
}

int dispatch(Server& s, int listener, int stop_fd) {
    bool dependency_writable = false;
    for (;;) {
        if (const auto error = s.notification.prepare_scan())
            return error;
        fire(s.config, Gate::drained);
        pump_dependencies(s, dependency_writable);
        dependency_writable = false;
        s.lock();
        s.reap();
        s.unlock();
        s.reclaim();

        constexpr unsigned dependency_index = 3 + connection_limit;
        pollfd events[dependency_index + 1]{
            {listener, POLLIN, 0}, {stop_fd, POLLIN, 0}, {s.notification.reader(), POLLIN, 0}};
        uint64_t deadline = UINT64_MAX;
        for (unsigned i = 0; i < connection_limit; ++i) {
            auto& c = s.connections[i];
            if (c.fd >= 0 && c.setup != SetupPhase::active) {
                if (monotonic_ns() >= c.setup_deadline) {
                    s.disconnect(c);
                    s.lock();
                    s.reap();
                    s.unlock();
                    s.reclaim();
                } else if (c.setup_deadline < deadline) {
                    deadline = c.setup_deadline;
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
        auto* dependency = s.config.transform_dependency;
        events[dependency_index] = {dependency ? dependency->descriptor() : -1,
                                    short(POLLIN | (s.dependency_blocked ? POLLOUT : 0)), 0};
        if (s.dependency_rescan)
            deadline = 0;
        fire(s.config, Gate::before_poll);
#if TUNIX_PERF_TESTS
        ++s.statistics.transport.polls;
#endif
        bool completion_ready;
        if (s.config.shared_completion_event)
            ++s.statistics.completion_waits;
        const int result =
            s.notification.wait(events, dependency_index + 1, deadline, completion_ready);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno;
        }
        if (completion_ready)
            ++s.statistics.completion_event_wakes;
        if (events[1].revents) {
            return 0;
        }
        if (events[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return EIO;
        }
        dependency_writable = events[dependency_index].revents & POLLOUT;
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

int run_service(int listener, int stop_fd, const Config& config, Statistics& statistics) {
    statistics = {};
    if (listener < 0 || stop_fd < 0 || listener == stop_fd || !config.instance || !config.workers ||
        config.workers > worker_limit || !config.slots || config.slots > max_slots ||
        !config.setup_timeout_ms || config.setup_timeout_ms > 60000) {
        if (listener >= 0) {
            close(listener);
        }
        return EINVAL;
    }
    if (config.transform_dependency &&
        (config.transform || config.transform_dependency->descriptor() < 0 ||
         config.transform_dependency->descriptor() == listener ||
         config.transform_dependency->descriptor() == stop_fd ||
         !config.transform_dependency->idle() ||
         !config.dependency_path.valid({getpid(), config.instance},
                                       config.transform_dependency->peer()))) {
        close(listener);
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
    int error = s.notification.initialize(config.shared_completion_event);
    if (!error) {
        for (; started < config.workers; ++started) {
            error = pthread_create(&workers[started], nullptr, worker, &s);
            if (error) {
                break;
            }
        }
        if (!error) {
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
            tunix_sync_get_stats(&s.statistics.dispatcher_waits, 1);
#endif
#if TUNIX_PERF_TESTS
            const auto execution_before = execution_snapshot();
#endif
            error = dispatch(s, listener, stop_fd);
#if TUNIX_PERF_TESTS
            add_execution(s.statistics.dispatcher_execution, execution_before);
            add_wakes(s.statistics.dispatcher_wakes);
#endif
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
            tunix_sync_get_stats(&s.statistics.dispatcher_waits, 0);
#endif
        }
    }
    close(listener);
    for (auto& c : s.connections) {
        s.disconnect(c);
    }
    retire_dependencies(s);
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
    s.reclaim();
    require(!statistics.remaining.requests && !statistics.remaining.bytes &&
            !statistics.remaining.responses);
    require(!pthread_cond_destroy(&s.work));
    require(!pthread_mutex_destroy(&s.mutex));
    s.~Server();
    free(allocation);
    return error;
}

static int connect_session(int scope, const char* name, uint64_t instance, pid_t server,
                           Session& session, SharedPool* pool, uint32_t payload_bytes,
                           unsigned timeout_ms, uid_t expected_uid) {
    if (pool && pool->size()) {
        errno = EBUSY;
        return -1;
    }
    if (!instance || server <= 0 || !timeout_ms || timeout_ms > 60000 || !payload_bytes ||
        payload_bytes > (pool ? max_slot_bytes : max_inline)) {
        errno = EINVAL;
        return -1;
    }
    const uint64_t deadline = monotonic_ns() + uint64_t(timeout_ms) * 1000000;
    const int fd = tunix_service_connect(scope, name, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    auto fail = [&](int error) {
        if (pool)
            pool->reset();
        close(fd);
        errno = error;
        return -1;
    };
    ucred peer{};
    socklen_t peer_size = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) || peer_size != sizeof(peer) ||
        peer.pid != server || peer.uid != (expected_uid == UINT32_MAX ? geteuid() : expected_uid)) {
        return fail(EPERM);
    }
    uint8_t bytes[setup_size];
    Setup setup{SetupKind::hello,
                {instance, 0},
                max_slots,
                payload_bytes,
                pool ? Transport::shared : Transport::copied};
    for (unsigned phase = 0; phase < 3; ++phase) {
        if (phase != 1) {
            require(encode_setup(setup, bytes, sizeof(bytes)));
        }
        for (;;) {
            if (!milliseconds_left(deadline)) {
                return fail(ETIMEDOUT);
            }
            ssize_t result;
            if (phase == 1 && pool) {
                result =
                    receive_pool_offer(fd, setup, setup, *pool) == 0 ? ssize_t(sizeof(bytes)) : -1;
            } else {
                result = phase == 1 ? receive_copied(fd, bytes, sizeof(bytes))
                                    : send(fd, bytes, sizeof(bytes), MSG_DONTWAIT | MSG_NOSIGNAL);
            }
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
            if ((!pool && !decode_setup(bytes, sizeof(bytes), setup)) ||
                setup.kind != SetupKind::offer || setup.identity.instance != instance ||
                setup.transport != (pool ? Transport::shared : Transport::copied) ||
                setup.slots > max_slots || setup.payload_bytes > payload_bytes) {
                return fail(EINVAL);
            }
            setup.kind = SetupKind::ready;
        }
    }
    session = {setup.identity, setup.slots, setup.payload_bytes, setup.transport};
    return fd;
}

int connect_copied(int scope, const char* name, uint64_t instance, pid_t server, Session& session,
                   unsigned timeout_ms, uid_t expected_uid) {
    return connect_session(scope, name, instance, server, session, nullptr, max_inline, timeout_ms,
                           expected_uid);
}

int connect_shared(int scope, const char* name, uint64_t instance, pid_t server, Session& session,
                   SharedPool& pool, uint32_t payload_bytes, unsigned timeout_ms,
                   uid_t expected_uid) {
    return connect_session(scope, name, instance, server, session, &pool, payload_bytes, timeout_ms,
                           expected_uid);
}
}
