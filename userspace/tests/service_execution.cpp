// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

extern "C" void event_wait_tests(int);
#include "../services/reference/runtime.hpp"
#include "../services/reference/client.hpp"
#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <sys/socket.h>
#include <poll.h>
#include <tunix/sync.h>
#include <tunix/sysctl.h>
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/resource.h>

#if TUNIX_SELF_TESTS
namespace {
using namespace service_reference;

constexpr int wait_mode = TUNIX_SERVICE_TEST_WAIT;
constexpr const char* wait_names[]{"auto", "park", "pause", "mwaitx", "waitpkg"};
static_assert(wait_mode >= TUNIX_SYNC_AUTO && wait_mode <= TUNIX_SYNC_WAITPKG);
tunix_sync_stats worker_waits{}, dispatcher_waits{};
uint64_t completion_waits{}, completion_event_wakes{};

void accumulate(tunix_sync_stats& total, const tunix_sync_stats& sample) {
    total.waits += sample.waits;
    total.wakes += sample.wakes;
    total.hardware_attempts += sample.hardware_attempts;
    total.pauses += sample.pauses;
}

void check(bool condition, const char* message) {
    if (!condition) {
        write(2, "service-execution: FAILED ", 26);
        write(2, message, strlen(message));
        write(2, "\n", 1);
        _exit(94);
    }
}

void ready(int fd, short events) {
    pollfd event{fd, events, 0};
    int result;
    do {
        result = poll(&event, 1, 5000);
    } while (result < 0 && errno == EINTR);
    check(result == 1, "bounded descriptor wait");
}

uint8_t read_byte(int fd) {
    ready(fd, POLLIN);
    uint8_t byte;
    check(read(fd, &byte, 1) == 1, "gate byte");
    return byte;
}

struct Gates {
    int events;
    int unblock;
    int resume;
    unsigned race;
    unsigned armed{};
    unsigned filled{};
};

void fill_notification(void* context, int fd) {
    auto& gates = *static_cast<Gates*>(context);
    if (__atomic_exchange_n(&gates.filled, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    check(__atomic_load_n(&gates.armed, __ATOMIC_ACQUIRE) == 2,
          "notification saturation requires held dispatcher");
    uint8_t bytes[4096]{};
    // Fill the actual nonblocking kernel pipe. Bound attempts independently of
    // its default capacity; the following one-byte notify must see EAGAIN.
    for (unsigned i = 0; i < 256; ++i) {
        const ssize_t result = write(fd, bytes, sizeof(bytes));
        if (result < 0 && errno == EAGAIN) {
            return;
        }
        check(result == sizeof(bytes), "fill completion notification pipe");
    }
    check(false, "bounded notification pipe capacity");
}

void gate(void* context, Gate stage, Identity identity, Key key) {
    auto& gates = *static_cast<Gates*>(context);
    if (gates.race == 9 && stage == Gate::dependency_submitted) {
        const uint8_t byte = 'D';
        check(write(gates.events, &byte, 1) == 1, "dependency continuation admitted");
    }
    if (gates.race == 4 && stage == Gate::committed && key.request == 1) {
        const uint8_t byte = 'C';
        check(write(gates.events, &byte, 1) == 1, "counter committed before service death");
        check(read_byte(gates.unblock) == 1, "hold committed request without reply");
    }
    if (gates.race == 4 && stage == Gate::delivered && key.request == 2) {
        const uint8_t byte = 'D';
        check(write(gates.events, &byte, 1) == 1, "other terminal queued before service death");
    }
    if (gates.race == 5 && stage == Gate::accepted) {
        const uint8_t byte = 'A';
        check(write(gates.events, &byte, 1) == 1, "acceptance without wire acknowledgement");
        check(read_byte(gates.unblock) == 1, "hold dispatcher before acknowledgement");
    }
    if ((gates.race == 1 || gates.race == 2 || gates.race == 8) && identity.connection == 1 &&
        key.request == 1) {
        if (stage == Gate::committed) {
            __atomic_store_n(&gates.armed, 1u, __ATOMIC_RELEASE);
            const uint8_t byte = 'C';
            check(write(gates.events, &byte, 1) == 1, "hold unpublished completion");
            check(read_byte(gates.unblock) == 1, "allow completion publication");
        } else if (stage == Gate::published) {
            const uint8_t byte = 'N';
            check(write(gates.events, &byte, 1) == 1, "completion notification published");
        }
    }
    if ((gates.race == 1 || gates.race == 2 || gates.race == 8) &&
        stage == (gates.race == 2 ? Gate::before_poll : Gate::drained)) {
        unsigned expected = 1;
        if (__atomic_compare_exchange_n(&gates.armed, &expected, 2u, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            const uint8_t byte = 'P';
            check(write(gates.events, &byte, 1) == 1, "dispatcher poll gate");
            check(read_byte(gates.resume) == 1, "resume dispatcher after publication");
        }
    }
    if (gates.race == 3 && stage == Gate::delivered) {
        const uint8_t byte = 'D';
        check(write(gates.events, &byte, 1) == 1, "terminal queued without client consumption");
    }
    if ((!gates.race || gates.race == 6 || gates.race == 7 || gates.race == 10) &&
        stage == Gate::claimed && identity.connection == 1 && key.request <= 2) {
        const uint8_t byte = uint8_t(key.request);
        check(write(gates.events, &byte, 1) == 1, "publish worker gate");
        check(read_byte(gates.unblock) == 1, "release worker gate");
    }
    if (gates.race == 10 && stage == Gate::accepted && key.request == max_slots) {
        const uint8_t byte = 'A';
        check(write(gates.events, &byte, 1) == 1, "all downstream requests accepted");
    }
    if ((gates.race == 6 || gates.race == 7) && stage == Gate::accepted && key.request == 3) {
        const uint8_t byte = 'A';
        check(write(gates.events, &byte, 1) == 1, "third request queued before client death");
    }
    if (gates.race == 7 && stage == Gate::accepted && key.request == 4) {
        const uint8_t byte = 'L';
        check(write(gates.events, &byte, 1) == 1,
              "inherited endpoint remains live after owner exit");
    }
    if ((gates.race == 6 || gates.race == 7) && stage == Gate::disconnected) {
        const uint8_t byte = 'X';
        check(write(gates.events, &byte, 1) == 1, "client EOF observed before worker release");
    }
    if (stage == Gate::stopping) {
        const uint8_t byte = 'S';
        check(write(gates.events, &byte, 1) == 1, "publish stop gate");
    }
}

struct Harness {
    int scope, stop, report, events, unblock, resume;
    pid_t pid;
    uint64_t instance;
};

Harness start(bool gates_enabled, unsigned request_limit = 32, unsigned race = 0,
              int existing_scope = -1, bool fail_snapshot = false, bool shared_completion = true,
              Harness* downstream = nullptr, bool shared_dependency = false) {
    static uint64_t next_instance = 73;
    const uint64_t instance = next_instance++;
    const int scope = existing_scope >= 0 ? fcntl(existing_scope, F_DUPFD_CLOEXEC, 0)
                                          : tunix_service_scope(O_CLOEXEC);
    int stop[2], report[2], events[2], unblock[2], resume[2];
    check(scope >= 0 && !pipe2(stop, O_CLOEXEC) && !pipe2(report, O_CLOEXEC) &&
              !pipe2(events, O_CLOEXEC) && !pipe2(unblock, O_CLOEXEC) && !pipe2(resume, O_CLOEXEC),
          "launcher resources");
    const pid_t pid = fork();
    check(pid >= 0, "service fork");
    if (!pid) {
        close(stop[1]);
        close(report[0]);
        close(events[0]);
        close(unblock[1]);
        close(resume[1]);
        ServiceClient dependency;
        if (downstream) {
            close(downstream->stop);
            close(downstream->report);
            close(downstream->events);
            close(downstream->unblock);
            close(downstream->resume);
            const int error = shared_dependency
                                  ? dependency.connect_shared(downstream->scope, "reference",
                                                              downstream->instance, downstream->pid)
                                  : dependency.connect(downstream->scope, "reference",
                                                       downstream->instance, downstream->pid);
            check(!error, "connect declared downstream service");
            close(downstream->scope);
        }
        const int listener = tunix_service_listen(scope, "reference",
                                                  SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 4);
        check(listener >= 0, "publish reference listener");
        close(scope);
        Config config{};
        config.instance = instance;
        config.allowed_uid = geteuid();
        config.setup_timeout_ms = 500;
        config.budget.requests = request_limit;
        config.fail_snapshot_allocation = fail_snapshot;
        config.shared_completion_event = shared_completion && race != 8;
        if (downstream) {
            config.transform_dependency = &dependency;
            config.dependency_path = {
                2, {{getpid(), instance}, {downstream->pid, downstream->instance}}};
        }
        Gates gates{events[1], unblock[0], resume[0], race};
        if (gates_enabled) {
            config.gate = gate;
            config.before_notify = race == 8 ? fill_notification : nullptr;
            config.gate_context = &gates;
        }
        check(!tunix_device_rights_limit(0) && !tunix_cap_enter(), "confine reference service");
        const uint8_t byte = 'R';
        check(write(events[1], &byte, 1) == 1, "listener ready");
        Statistics statistics{};
        check(!run_service(listener, stop[0], config, statistics), "dispatcher return");
        check(write(report[1], &statistics, sizeof(statistics)) == sizeof(statistics),
              "final accounting");
        close(stop[0]);
        close(report[1]);
        close(events[1]);
        close(unblock[0]);
        close(resume[0]);
        _exit(0);
    }
    close(stop[0]);
    close(report[1]);
    close(events[1]);
    close(unblock[0]);
    close(resume[0]);
    check(read_byte(events[0]) == 'R', "service ready");
    return {scope, stop[1], report[0], events[0], unblock[1], resume[1], pid, instance};
}

Statistics finish(Harness& h, bool request_stop = true) {
    if (request_stop) {
        const uint8_t byte = 1;
        check(write(h.stop, &byte, 1) == 1, "request clean stop");
    }
    Statistics statistics{};
    ready(h.report, POLLIN);
    check(read(h.report, &statistics, sizeof(statistics)) == sizeof(statistics), "read accounting");
    int status;
    check(waitpid(h.pid, &status, 0) == h.pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "join service process");
    check(statistics.workers_started == 2 && !statistics.remaining.requests &&
              !statistics.remaining.bytes && !statistics.remaining.responses,
          "fixed workers and exact credit reclamation");
    accumulate(worker_waits, statistics.worker_waits);
    accumulate(dispatcher_waits, statistics.dispatcher_waits);
    completion_waits += statistics.completion_waits;
    completion_event_wakes += statistics.completion_event_wakes;
    check(tunix_service_connect(h.scope, "reference", SOCK_NONBLOCK) == -1 && errno == ENOENT,
          "listener name retired");
    close(h.scope);
    close(h.stop);
    close(h.report);
    close(h.events);
    close(h.unblock);
    close(h.resume);
    return statistics;
}

struct Client {
    int fd;
    Session session;
};

Client connect(const Harness& h) {
    Client client{};
    client.fd = connect_copied(h.scope, "reference", h.instance, h.pid, client.session);
    check(client.fd >= 0 && client.session.slots == max_slots &&
              client.session.payload_bytes == max_inline &&
              fcntl(client.fd, F_GETFD) == FD_CLOEXEC && (fcntl(client.fd, F_GETFL) & O_NONBLOCK),
          "authenticated copied setup");
    return client;
}

bool send_bytes(int fd, const uint8_t* bytes, size_t size, bool allow_pressure_close = false) {
    for (;;) {
        const ssize_t count = send(fd, bytes, size, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (count == ssize_t(size))
            return true;
        if (allow_pressure_close && count < 0 && errno == EPIPE)
            return false;
        if (count >= 0 || (errno != EINTR && errno != EAGAIN)) {
            dprintf(2, "service-execution: send count=%lld bytes=%zu errno=%d\n", (long long)count,
                    size, errno);
            check(false, "send complete record");
        }
        ready(fd, POLLOUT);
    }
}

void control(Client& client, Kind kind, Key key) {
    Record record{};
    record.kind = kind;
    record.identity = client.session.identity;
    record.key = key;
    uint8_t bytes[wire_size];
    check(encode_header(record, bytes, sizeof(bytes)), "control encoding");
    send_bytes(client.fd, bytes, sizeof(bytes));
}

bool submit(Client& client, Key key, uint32_t length = max_inline, bool counter = false,
            bool expired = false, bool allow_pressure_close = false) {
    Record record{};
    record.kind = Kind::submit;
    record.identity = client.session.identity;
    record.key = key;
    record.code = uint32_t(counter ? Operation::counter : Operation::transform);
    record.input_size = record.inline_size = counter ? 0 : length;
    record.output_size = counter ? 8 : length;
    record.flags = inline_flag | (expired ? deadline_flag : 0);
    uint8_t bytes[wire_size + max_inline];
    check(encode_header(record, bytes, sizeof(bytes)), "submit encoding");
    for (uint32_t i = 0; i < record.input_size; ++i) {
        bytes[wire_size + i] = uint8_t(key.request + i);
    }
    return send_bytes(client.fd, bytes, wire_size + record.inline_size, allow_pressure_close);
}

struct Reply {
    Record record;
    uint8_t bytes[wire_size + max_inline];
};

Reply receive(Client& client) {
    Reply reply{};
    for (;;) {
        const ssize_t count = receive_copied(client.fd, reply.bytes, sizeof(reply.bytes));
        if (count > 0) {
            check(decode_record(reply.bytes, size_t(count), client.session.identity, reply.record),
                  "decode correlated response");
            return reply;
        }
        check(count < 0 && (errno == EAGAIN || errno == EINTR), "receive live response");
        ready(client.fd, POLLIN);
    }
}

void verify_transform(const Reply& reply, unsigned length) {
    check(reply.record.kind == Kind::terminal && reply.record.code == uint32_t(Outcome::done) &&
              reply.record.inline_size == length,
          "transform outcome and bounds");
    for (unsigned i = 0; i < length; ++i) {
        check(reply.bytes[wire_size + i] == (uint8_t(reply.record.key.request + i) ^ 0x5a),
              "private snapshot/output contents");
    }
}

void clients_and_setup() {
    auto h = start(false);
    int fd = tunix_service_connect(h.scope, "reference", SOCK_NONBLOCK);
    check(fd >= 0, "unresponsive setup peer");
    ready(fd, POLLIN);
    uint8_t byte;
    check(recv(fd, &byte, 1, MSG_DONTWAIT) == 0, "setup deadline closes peer");
    close(fd);
    Session ignored{};
    check(connect_copied(h.scope, "reference", h.instance + 1, h.pid, ignored) == -1,
          "reject wrong instance");

    // Copied mode gives the kernel no descriptor install slots; CTRUNC rejects
    // any offered handle without installing it, including during setup.
    fd = tunix_service_connect(h.scope, "reference", SOCK_NONBLOCK);
    const int memory = tunix_shm_create(4096, O_CLOEXEC);
    check(fd >= 0 && memory >= 0, "ancillary rejection resources");
    uint8_t setup[setup_size];
    check(encode_setup({SetupKind::hello, {h.instance, 0}, max_slots, max_inline}, setup,
                       sizeof(setup)),
          "setup encoding");
    alignas(cmsghdr) uint8_t ancillary[CMSG_SPACE(sizeof(int))]{};
    iovec vector{setup, sizeof(setup)};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    message.msg_control = ancillary;
    message.msg_controllen = sizeof(ancillary);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(sizeof(int));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(header), &memory, sizeof(memory));
    check(sendmsg(fd, &message, MSG_NOSIGNAL) == sizeof(setup), "unexpected handle send");
    close(memory);
    ready(fd, POLLIN);
    check(recv(fd, &byte, 1, MSG_DONTWAIT) == 0, "unexpected handle closes peer");
    close(fd);

    Client held[connection_limit];
    for (auto& client : held) {
        client = connect(h);
    }
    fd = tunix_service_connect(h.scope, "reference", SOCK_NONBLOCK);
    check(fd >= 0, "capacity plus one transport connection");
    ready(fd, POLLIN);
    check(recv(fd, &byte, 1, MSG_DONTWAIT) == 0, "connection cap rejects excess peer");
    close(fd);
    for (auto& client : held) {
        const uint8_t malformed = 0;
        send_bytes(client.fd, &malformed, 1);
        ready(client.fd, POLLIN);
        check(recv(client.fd, &byte, 1, MSG_DONTWAIT) == 0,
              "malformed peer retired before slot reuse");
        close(client.fd);
    }

    pid_t children[4];
    for (auto& child : children) {
        child = fork();
        check(child >= 0, "independent client fork");
        if (!child) {
            close(h.stop);
            close(h.report);
            close(h.events);
            close(h.unblock);
            close(h.resume);
            auto client = connect(h);
            close(h.scope);
            for (unsigned round = 0; round < 16; ++round) {
                bool acknowledged[max_slots]{}, done[max_slots]{};
                for (unsigned slot = 0; slot < max_slots; ++slot) {
                    submit(client, {round * max_slots + slot + 1, round + 1, slot});
                }
                unsigned completed = 0;
                while (completed < max_slots) {
                    const auto reply = receive(client);
                    const auto& r = reply.record;
                    const unsigned slot = r.key.slot;
                    check(slot < max_slots && r.key.request == round * max_slots + slot + 1 &&
                              r.key.generation == round + 1,
                          "request/slot correlation");
                    if (r.kind == Kind::accepted) {
                        check(!acknowledged[slot] && !done[slot],
                              "unique acceptance before result");
                        acknowledged[slot] = true;
                    } else {
                        check(acknowledged[slot] && !done[slot], "one terminal after acceptance");
                        verify_transform(reply, max_inline);
                        done[slot] = true;
                        ++completed;
                    }
                }
                for (unsigned slot = 0; slot < max_slots; ++slot) {
                    control(client, Kind::release, {round * max_slots + slot + 1, round + 1, slot});
                }
            }
            shutdown(client.fd, SHUT_RDWR);
            close(client.fd);
            _exit(0);
        }
    }
    for (pid_t child : children) {
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "independent client retirement");
    }
    const auto statistics = finish(h);
    check(statistics.accepted == 512 && statistics.completed == 512 &&
              statistics.peak_requests <= 32,
          "bounded multiplexed completion/accounting");
    const char done[] = "userspace: service copied setup/multiplexing passed\n";
    write(1, done, sizeof(done) - 1);
}

void wait_workers(Harness& h) {
    const uint8_t first = read_byte(h.events), second = read_byte(h.events);
    check((first == 1 && second == 2) || (first == 2 && second == 1),
          "both workers held before execution");
}

void release_workers(Harness& h) {
    const uint8_t bytes[]{1, 1};
    check(write(h.unblock, bytes, sizeof(bytes)) == sizeof(bytes), "release both worker gates");
}

void cancellation_and_pressure() {
    auto h = start(true, 8);
    auto client = connect(h);
    for (unsigned slot = 0; slot < max_slots; ++slot) {
        submit(client, {slot + 1, 1, slot}, 32, slot < 2, slot == 3);
    }
    wait_workers(h);
    bool acknowledged[max_slots]{};
    for (unsigned i = 0; i < max_slots; ++i) {
        const auto r = receive(client).record;
        check(r.kind == Kind::accepted && r.key.slot < max_slots && !acknowledged[r.key.slot],
              "all reservations accepted while workers held");
        acknowledged[r.key.slot] = true;
    }
    auto stalled = connect(h);
    // Fill both copied transport directions and the single pending
    // rejection. Each zero-inline response occupies its header and wire record.
    int copied_queue_bytes = 0;
    socklen_t size = sizeof(copied_queue_bytes);
    check(!getsockopt(stalled.fd, SOL_SOCKET, SO_SNDBUF, &copied_queue_bytes, &size) &&
              copied_queue_bytes >= int(sizeof(uint32_t) + wire_size),
          "get copy queue capacity");
    const unsigned records_per_queue = copied_queue_bytes / (sizeof(uint32_t) + wire_size);
    bool pressure_closed = false;
    for (unsigned i = 0; i < 2 * records_per_queue + 1; ++i) {
        if (!submit(stalled, {i + 1, 1, 0}, 0, /*counter=*/true,
                    /*expired=*/false, /*allow_pressure_close=*/true)) {
            // POLLOUT can describe a residual smaller than a response.
            // Teardown at that boundary is valid only after saturation.
            check(i > records_per_queue, "stalled peer closed before response saturation");
            pressure_closed = true;
            break;
        }
    }
    if (pressure_closed) {
        for (unsigned i = 0; i < records_per_queue; ++i) {
            const auto response = receive(stalled).record;
            check(response.kind == Kind::rejected && response.key.request == i + 1,
                  "saturated peer's rejection records survive close");
        }
        uint8_t bytes[wire_size];
        check(receive_copied(stalled.fd, bytes, sizeof(bytes)) == 0,
              "saturated peer closes after its rejection records");
        puts("userspace: service saturated peer preserved rejection records through EOF");
    }
    control(client, Kind::cancel, {3, 1, 2});
    auto cancelled = receive(client).record;
    check(cancelled.kind == Kind::terminal && cancelled.key.request == 3 &&
              cancelled.code == uint32_t(Outcome::cancelled),
          "queued cancellation progresses beside blocked outbox");
    control(client, Kind::cancel, {3, 1, 2});
    control(client, Kind::cancel, {1, 1, 0});
    release_workers(h);
    bool completed[max_slots]{};
    completed[2] = true;
    unsigned counter_values = 0;
    for (unsigned i = 0; i < max_slots - 1; ++i) {
        const auto reply = receive(client);
        const auto& r = reply.record;
        const unsigned slot = r.key.slot;
        check(slot < max_slots && r.kind == Kind::terminal && !completed[slot] &&
                  r.key.request == slot + 1,
              "one terminal per held request");
        completed[slot] = true;
        if (slot < 2) {
            check(r.code == uint32_t(Outcome::done) && r.inline_size == 8,
                  "claimed counter completes");
            uint64_t value = 0;
            for (unsigned j = 0; j < 8; ++j) {
                value |= uint64_t(reply.bytes[wire_size + j]) << (j * 8);
            }
            check(value == 1 || value == 2, "service-local counter commit");
            counter_values |= 1u << value;
        } else if (slot == 3) {
            check(r.code == uint32_t(Outcome::expired) && r.inline_size == 0,
                  "queued start deadline");
        } else {
            verify_transform(reply, 32);
        }
    }
    check(counter_values == 6, "unique counter effects");
    shutdown(stalled.fd, SHUT_RDWR);
    close(stalled.fd);
    for (unsigned slot = 0; slot < max_slots; ++slot) {
        control(client, Kind::release, {slot + 1, 1, slot});
    }
    control(client, Kind::release, {3, 1, 2});
    submit(client, {9, 2, 0}, 32);
    check(receive(client).record.kind == Kind::accepted, "released credit reusable");
    verify_transform(receive(client), 32);
    control(client, Kind::release, {9, 2, 0});
    close(client.fd);
    const auto statistics = finish(h);
    check(statistics.peak_requests == 8 && statistics.cancelled == 1 && statistics.expired == 1 &&
              statistics.rejected > records_per_queue && statistics.send_blocked > 0 &&
              statistics.counter == 2,
          "bounded rejection/backpressure and no-effect outcomes");
    const char done[] = "userspace: service cancellation/deadline/backpressure passed\n";
    write(1, done, sizeof(done) - 1);
}

void shutdown_in_flight() {
    auto h = start(true);
    auto client = connect(h);
    for (unsigned slot = 0; slot < 3; ++slot) {
        submit(client, {slot + 1, 1, slot}, 0, true);
    }
    wait_workers(h);
    for (unsigned i = 0; i < 3; ++i) {
        check(receive(client).record.kind == Kind::accepted, "shutdown requests accepted");
    }
    const uint8_t byte = 1;
    check(write(h.stop, &byte, 1) == 1 && read_byte(h.events) == 'S',
          "stop before releasing execution");
    release_workers(h);
    const auto statistics = finish(h, false);
    uint8_t scratch;
    check(recv(client.fd, &scratch, 1, MSG_DONTWAIT) == 0,
          "shutdown wakes peer with unknown outcomes");
    close(client.fd);
    check(statistics.accepted == 3 && statistics.completed == 2 && statistics.counter == 2,
          "shutdown retires queued work and joins executing owners");
    const char done[] = "userspace: service in-flight shutdown/reclamation passed\n";
    write(1, done, sizeof(done) - 1);
}

void completion_enrollment() {
    // Both backends must survive publication after scanning and before park.
    // Saturation is meaningful only for the explicitly selected pipe backend.
    const unsigned races[]{1, 2, 8, 1, 2};
    for (unsigned fixture = 0; fixture < 5; ++fixture) {
        const auto race = races[fixture];
        const bool shared = fixture >= 3;
        auto h = start(true, 32, race, -1, false, shared);
        auto client = connect(h);
        submit(client, {1, 1, 0}, 32);
        check(receive(client).record.kind == Kind::accepted, "race request accepted");
        bool dispatcher_held = false;
        for (;;) {
            const uint8_t event = read_byte(h.events);
            if (event == 'C') {
                break;
            }
            check(event == 'P' && !dispatcher_held, "dispatcher/worker gate ordering");
            dispatcher_held = true;
        }
        // If the dispatcher already parked before the worker armed the hook,
        // wake it with a harmless CANCEL of this executing request.
        control(client, Kind::cancel, {1, 1, 0});
        if (!dispatcher_held) {
            check(read_byte(h.events) == 'P', "dispatcher stopped at enrollment boundary");
        }
        const uint8_t byte = 1;
        check(write(h.unblock, &byte, 1) == 1 && read_byte(h.events) == 'N',
              "publish completion while dispatcher held");
        check(write(h.resume, &byte, 1) == 1, "resume scan/poll after publication");
        verify_transform(receive(client), 32);
        control(client, Kind::release, {1, 1, 0});
        close(client.fd);
        const auto statistics = finish(h);
        check(statistics.accepted == 1 && statistics.completed == 1,
              "completion survived notification/enrollment race");
        check(shared ? statistics.completion_waits && statistics.completion_event_wakes
                     : !statistics.completion_waits && !statistics.completion_event_wakes,
              "selected completion backend exercised");
        check(race != 8 || statistics.notification_full == 1,
              "saturated notification pipe preserves ledger completion");
    }
    const char done[] = "userspace: service completion enrollment races passed\n";
    write(1, done, sizeof(done) - 1);
}

void premature_release_pressure() {
    auto h = start(true, 32, 3);
    tunix_sysctl_request setting{};
    setting.version = TUNIX_SYSCTL_VERSION;
    setting.bytes = sizeof(setting);
    setting.operation = TU_SYSCTL_READ;
    strcpy(setting.name, "net.core.wmem_default");
    check(!tunix_sysctl(&setting), "read default send budget");
    const auto previous = setting.value;
    setting.operation = TU_SYSCTL_WRITE;
    setting.flags = 0;
    setting.value = 16 * 1024;
    check(!tunix_sysctl(&setting), "use small queues for pressure fixture");
    auto client = connect(h);
    setting.flags = 0;
    setting.value = previous;
    check(!tunix_sysctl(&setting), "restore default send budget");
    unsigned delivered = 0;
    bool closed = false;
    // A hostile client releases on an external test signal without consuming its
    // replies. The kernel byte queue can now fill despite available request credit.
    for (unsigned id = 1; id <= 16; ++id) {
        submit(client, {id, id, 0});
        pollfd events[2]{{h.events, POLLIN, 0}, {client.fd, 0, 0}};
        check(poll(events, 2, 5000) > 0, "bounded byte-pressure response");
        if (events[1].revents & (POLLHUP | POLLERR)) {
            closed = true;
            break;
        }
        check(read_byte(h.events) == 'D', "terminal delivery gate");
        ++delivered;
        control(client, Kind::release, {id, id, 0});
    }
    check(closed && delivered >= 10, "unserviceable POLLOUT closes peer instead of spinning");
    unsigned terminals = 0;
    for (;;) {
        uint8_t bytes[wire_size + max_inline];
        const ssize_t count = receive_copied(client.fd, bytes, sizeof(bytes));
        if (!count) {
            break;
        }
        Record response{};
        check(count > 0 && decode_record(bytes, size_t(count), client.session.identity, response),
              "drain queued responses before EOF");
        if (response.kind == Kind::terminal) {
            ++terminals;
        }
    }
    check(terminals == delivered, "queued terminal results survive peer close");
    close(client.fd);
    const auto statistics = finish(h);
    check(statistics.send_blocked > 0, "actual byte-capacity pressure");
    const char done[] = "userspace: service byte-pressure disconnect passed\n";
    write(1, done, sizeof(done) - 1);
}

uint64_t wait_deadline() {
    return monotonic_ns() + 5000000000;
}

void open_client(CopiedClient& client, const Harness& h, bool shared = false) {
    check(!(shared ? client.connect_shared(h.scope, "reference", h.instance, h.pid)
                   : client.connect(h.scope, "reference", h.instance, h.pid)),
          "open token client");
}

struct InterruptWait {
    pid_t tid;
    unsigned done{};
};

volatile sig_atomic_t wait_signals;

void interrupt_handler(int) {
    wait_signals = 1;
}

void* interrupt_wait(void* pointer) {
    auto& interrupt = *static_cast<InterruptWait*>(pointer);
    for (unsigned i = 0; i < 200 && !__atomic_load_n(&interrupt.done, __ATOMIC_ACQUIRE); ++i) {
        check(!tgkill(getpid(), interrupt.tid, SIGUSR1), "signal client wait owner");
        const timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    return nullptr;
}

void client_tokens(bool shared = false) {
    auto h = start(true);
    CopiedClient client;
    open_client(client, h, shared);
    RequestToken tokens[max_slots];
    const uint8_t input[]{7, 19, 251};
    for (unsigned i = 0; i < max_slots; ++i) {
        check(!client.submit(i < 2 ? Operation::counter : Operation::transform,
                             i < 2 ? nullptr : input, i < 2 ? 0 : sizeof(input), 8, tokens[i],
                             i == 3 ? monotonic_ns() - 1 : 0),
              "bounded token publication");
    }
    wait_workers(h);
    RequestToken untouched = tokens[0];
    check(client.submit(Operation::counter, nullptr, 0, 8, untouched) == -1 && errno == EAGAIN &&
              untouched.key.request == tokens[0].key.request,
          "full client table preserves token and ownership");
    RequestResult result{};
    check(client.wait(tokens[0], result, monotonic_ns() + 1000000) == -1 && errno == ETIMEDOUT,
          "local deadline ends only wait");
    check(!client.inspect(tokens[0], result) && result.state == RequestState::accepted &&
              result.accepted && client.release(tokens[0]) == -1 && errno == EBUSY,
          "timed-out accepted request retains slot");
    auto forged = tokens[0];
    ++forged.identity.instance;
    check(client.inspect(forged, result) == -1 && errno == EINVAL,
          "token includes service incarnation");

    struct sigaction action{}, previous{};
    action.sa_handler = interrupt_handler;
    sigset_t signal{}, old_mask{};
    sigemptyset(&signal);
    sigaddset(&signal, SIGUSR1);
    check(!sigaction(SIGUSR1, &action, &previous) && !sigprocmask(SIG_UNBLOCK, &signal, &old_mask),
          "prepare interrupted client wait");
    wait_signals = 0;
    InterruptWait interrupt{gettid()};
    pthread_t sender;
    check(!pthread_create(&sender, nullptr, interrupt_wait, &interrupt), "client signal sender");
    const int waited = client.wait(tokens[0], result, wait_deadline());
    const int wait_error = errno;
    __atomic_store_n(&interrupt.done, 1u, __ATOMIC_RELEASE);
    check(!pthread_join(sender, nullptr), "join client signal sender");
    check(waited == -1 && wait_error == EINTR && wait_signals &&
              !client.inspect(tokens[0], result) && result.state == RequestState::accepted,
          "EINTR retains accepted request");
    check(!sigaction(SIGUSR1, &previous, nullptr) && !sigprocmask(SIG_SETMASK, &old_mask, nullptr),
          "restore signal state after wait");

    check(!client.cancel(tokens[2]) && !client.cancel(tokens[2]) &&
              !client.wait(tokens[2], result, wait_deadline()) &&
              result.state == RequestState::terminal && result.outcome == Outcome::cancelled &&
              !result.size,
          "coalesced cancellation after timeout leaves one no-effect result");
    const RequestToken stale = tokens[2];
    check(
        !client.release(tokens[2]) && client.release(stale) == -1 && errno == EINVAL &&
            !client.submit(Operation::transform, input, sizeof(input), sizeof(input), tokens[2]) &&
            tokens[2].key.slot == stale.key.slot &&
            tokens[2].key.generation == stale.key.generation + 1 &&
            client.inspect(stale, result) == -1 && errno == EINVAL,
        "ordered release/reuse rejects stale tokens");
    release_workers(h);
    for (unsigned i = 0; i < max_slots; ++i) {
        check(!client.wait(tokens[i], result, wait_deadline()) &&
                  result.state == RequestState::terminal && result.accepted,
              "collect late completion after timeout and EINTR");
        if (i == 3) {
            check(result.outcome == Outcome::expired && !result.size,
                  "service start deadline independent of local wait deadline");
        } else {
            check(result.outcome == Outcome::done && result.size == (i < 2 ? 8 : sizeof(input)),
                  "completed token output bounds");
            if (i >= 2) {
                for (unsigned j = 0; j < sizeof(input); ++j) {
                    check(result.data[j] == (input[j] ^ 0x5a), "private token output");
                }
            }
        }
        check(!client.release(tokens[i]), "release final token");
    }
    client.abandon();
    const auto statistics = finish(h);
    check(statistics.accepted == 9 && statistics.counter == 2 && statistics.cancelled == 1 &&
              statistics.expired == 1,
          "token lifecycle exact server outcomes");

    auto limited = start(true, 1);
    CopiedClient retry;
    open_client(retry, limited, shared);
    RequestToken held, rejected;
    check(!retry.submit(Operation::counter, nullptr, 0, 8, held) && read_byte(limited.events) == 1,
          "hold service admission budget");
    for (unsigned i = 0; i < 2; ++i) {
        check(!retry.submit(Operation::counter, nullptr, 0, 8, rejected) &&
                  rejected.key.slot == 1 && rejected.key.generation == 1 &&
                  !retry.wait(rejected, result, wait_deadline()) &&
                  result.state == RequestState::rejected && !result.accepted &&
                  !retry.release(rejected),
              "rejected submission consumes ID but preserves slot generation");
    }
    const uint8_t byte = 1;
    check(write(limited.unblock, &byte, 1) == 1 && !retry.wait(held, result, wait_deadline()) &&
              !retry.release(held),
          "complete admitted request after overload");
    retry.abandon();
    check(finish(limited).rejected == 2, "exact overload rejection count");
    const char done[] = "userspace: service client tokens/timeout/EINTR passed\n";
    write(1, done, sizeof(done) - 1);
}

void kill_service(Harness& h) {
    check(!kill(h.pid, SIGKILL), "kill reference service");
    int status;
    check(waitpid(h.pid, &status, 0) == h.pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "service death and retirement");
    check(tunix_service_connect(h.scope, "reference", SOCK_NONBLOCK) == -1 && errno == ENOENT,
          "dead service name retired");
    close(h.scope);
    close(h.stop);
    close(h.report);
    close(h.events);
    close(h.unblock);
    close(h.resume);
}

void client_unknown_and_restart(bool shared = false) {
    auto h = start(true, 32, 4);
    CopiedClient client;
    open_client(client, h, shared);
    RequestToken committed, delivered;
    check(!client.submit(Operation::counter, nullptr, 0, 8, committed) &&
              !client.submit(Operation::counter, nullptr, 0, 8, delivered),
          "publish counter operations before crash");
    const uint8_t first = read_byte(h.events), second = read_byte(h.events);
    check((first == 'C' && second == 'D') || (first == 'D' && second == 'C'),
          "one counter committed without reply, another reply queued");
    const int scope = fcntl(h.scope, F_DUPFD_CLOEXEC, 0);
    check(scope >= 0, "supervisor retains scope for restart");
    kill_service(h);
    RequestResult result{};
    check(!client.wait(committed, result, wait_deadline()) &&
              result.state == RequestState::unknown && result.accepted && client.descriptor() == -1,
          "committed without terminal is unknown even after ACCEPTED");
    check(!client.wait(delivered, result, wait_deadline()) &&
              result.state == RequestState::terminal && result.outcome == Outcome::done &&
              result.size == 8,
          "queued terminal drained before EOF remains authoritative");
    RequestToken ignored;
    check(client.submit(Operation::counter, nullptr, 0, 8, ignored) == -1 && errno == EPIPE,
          "dead client never reconnects or replays");
    check(!client.release(committed) && !client.release(delivered),
          "retire dead connection tokens");

    auto restarted = start(false, 32, 0, scope);
    close(scope);
    CopiedClient fresh;
    open_client(fresh, restarted, shared);
    RequestToken new_request;
    check(!fresh.submit(Operation::counter, nullptr, 0, 8, new_request) &&
              new_request.identity.instance != committed.identity.instance &&
              fresh.inspect(committed, result) == -1 && errno == EINVAL &&
              !fresh.wait(new_request, result, wait_deadline()) &&
              result.state == RequestState::terminal && result.size == 8,
          "fresh handshake and tokens for same-name restart");
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        value |= uint64_t(result.data[i]) << (8 * i);
    }
    check(value == 1 && !fresh.release(new_request), "restart has no automatic uncertain replay");
    fresh.abandon();
    check(finish(restarted).counter == 1, "new instance performed only explicit operation");

    auto unacknowledged = start(true, 32, 5);
    CopiedClient unacked;
    open_client(unacked, unacknowledged, shared);
    RequestToken token;
    check(!unacked.submit(Operation::counter, nullptr, 0, 8, token) &&
              read_byte(unacknowledged.events) == 'A',
          "service accepted before acknowledgement");
    check(unacked.wait(token, result, monotonic_ns() + 1000000) == -1 && errno == ETIMEDOUT &&
              !unacked.inspect(token, result) && result.state == RequestState::submitted &&
              !result.accepted,
          "local timeout before ACCEPTED retains submitted token");
    kill_service(unacknowledged);
    check(!unacked.wait(token, result, wait_deadline()) && result.state == RequestState::unknown &&
              !result.accepted && !unacked.release(token),
          "missing ACCEPTED cannot prove nonexecution");
    const char done[] = "userspace: service client unknown/restart passed\n";
    write(1, done, sizeof(done) - 1);
}

void client_invalid_replies() {
    for (unsigned scenario = 0; scenario < 5; ++scenario) {
        const int scope = tunix_service_scope(O_CLOEXEC);
        int published[2];
        check(scope >= 0 && !pipe2(published, O_CLOEXEC), "invalid peer resources");
        const pid_t child = fork();
        check(child >= 0, "invalid peer fork");
        if (!child) {
            close(published[0]);
            const int listener =
                tunix_service_listen(scope, "invalid", SOCK_SEQPACKET | SOCK_CLOEXEC, 1);
            close(scope);
            const uint8_t byte = 1;
            check(listener >= 0 && write(published[1], &byte, 1) == 1, "invalid peer ready");
            close(published[1]);
            const int fd = tunix_service_accept(listener, SOCK_NONBLOCK | SOCK_CLOEXEC);
            check(fd >= 0, "invalid peer accept");
            close(listener);
            uint8_t bytes[wire_size + max_inline]{};
            ready(fd, POLLIN);
            Setup setup{};
            check(receive_copied(fd, bytes, sizeof(bytes)) == setup_size &&
                      decode_setup(bytes, setup_size, setup),
                  "invalid peer HELLO");
            setup.kind = SetupKind::offer;
            setup.identity.connection = 1;
            check(encode_setup(setup, bytes, sizeof(bytes)), "invalid peer OFFER");
            send_bytes(fd, bytes, setup_size);
            ready(fd, POLLIN);
            check(receive_copied(fd, bytes, sizeof(bytes)) == setup_size, "invalid peer READY");
            ready(fd, POLLIN);
            const ssize_t count = receive_copied(fd, bytes, sizeof(bytes));
            Record request{};
            check(count > 0 && decode_record(bytes, size_t(count), setup.identity, request),
                  "invalid peer receives request");
            Record reply{};
            reply.identity = request.identity;
            reply.key = request.key;
            reply.kind = Kind::accepted;
            if (scenario != 0) {
                check(encode_header(reply, bytes, sizeof(bytes)), "invalid peer ACK");
                send_bytes(fd, bytes, wire_size);
            }
            if (scenario != 4) {
                reply.kind = Kind::terminal;
                reply.code = uint32_t(Outcome::done);
                reply.flags = inline_flag;
                reply.inline_size = reply.output_size = scenario == 3 ? 9 : 8;
            }
            if (scenario == 1) {
                ++reply.identity.instance;
            }
            if (scenario == 2) {
                ++reply.key.generation;
            }
            check(encode_header(reply, bytes, sizeof(bytes)), "encode invalid correlated reply");
            send_bytes(fd, bytes, wire_size + reply.inline_size);
            close(fd);
            _exit(0);
        }
        close(published[1]);
        check(read_byte(published[0]) == 1, "invalid peer published");
        close(published[0]);
        CopiedClient client;
        check(!client.connect(scope, "invalid", 900 + scenario, child), "connect invalid peer");
        RequestToken token;
        RequestResult result{};
        check(!client.submit(Operation::counter, nullptr, 0, 8, token) &&
                  client.wait(token, result, wait_deadline()) == -1 && errno == EINVAL &&
                  !client.inspect(token, result) && result.state == RequestState::unknown &&
                  client.descriptor() == -1 && !client.release(token),
              "reject early terminal, foreign/stale token, oversize output or duplicate ACK");
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
              "invalid peer retired");
        close(scope);
    }
    const char done[] = "userspace: service client reply validation passed\n";
    write(1, done, sizeof(done) - 1);
}

uint64_t wired_setting(const char* name, const uint64_t* update = nullptr) {
    tunix_sysctl_request request{};
    request.version = TUNIX_SYSCTL_VERSION;
    request.bytes = sizeof(request);
    request.operation = TU_SYSCTL_READ;
    strcpy(request.name, name);
    check(!tunix_sysctl(&request), "read wired shared-memory accounting");
    const auto previous = request.value;
    if (update) {
        request.flags = 0;
        request.operation = TU_SYSCTL_WRITE;
        request.value = *update;
        check(!tunix_sysctl(&request), "set wired shared-memory budget");
    }
    return previous;
}

uint64_t wired_objects() {
    return wired_setting("vm.wired_shm_objects");
}

void shared_setup_rejection() {
    const auto baseline = wired_objects();
    for (unsigned scenario = 0; scenario < 8; ++scenario) {
        SharedPool server, client;
        check(!server.create(2, 8192), "invalid shared offer objects");
        int sockets[2];
        check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets),
              "invalid shared offer transport");
        Setup setup{SetupKind::offer, {701, 1}, 2, 8192, Transport::shared};
        uint8_t bytes[setup_size + 1]{};
        check(encode_setup(setup, bytes, sizeof(bytes)), "encode shared offer");
        int extra = -1;
        int descriptors[3]{server.descriptor(0), server.descriptor(1), server.descriptor(0)};
        unsigned number = scenario < 3 ? scenario : 2;
        if (scenario == 2) {
            number = 3; // CTRUNC must close the two installed descriptors.
        }
        if (scenario == 3 || scenario == 4) {
            extra = tunix_shm_create(scenario == 3 ? 16384 : 4096, O_CLOEXEC);
            check(extra >= 0 && !tunix_shm_add_seals(extra, TU_SHM_SEAL_SEAL),
                  "invalid rights/size object");
            if (scenario == 4) {
                check(!tunix_fd_rights_limit(extra, TU_RIGHT_MAP_READ | TU_RIGHT_MAP_WRITE |
                                                        TU_RIGHT_STAT | TU_RIGHT_TRANSFER),
                      "attenuate wrong-size object");
            }
            descriptors[0] = extra;
        }
        if (scenario == 5) {
            extra = fcntl(server.descriptor(0), F_DUPFD_CLOEXEC, 0);
            check(extra >= 0 && !tunix_fd_rights_limit(extra, TU_RIGHT_MAP_READ | TU_RIGHT_STAT |
                                                                  TU_RIGHT_TRANSFER),
                  "same object with different delegated rights");
            descriptors[1] = extra;
        }
        if (scenario == 6) {
            bytes[40] = 1; // Reserved geometry byte.
        }
        alignas(cmsghdr) uint8_t ancillary[CMSG_SPACE(3 * sizeof(int))]{};
        const size_t length = scenario == 7 ? sizeof(bytes) : setup_size;
        iovec vector{bytes, length};
        msghdr message{};
        message.msg_iov = &vector;
        message.msg_iovlen = 1;
        if (number) {
            message.msg_control = ancillary;
            message.msg_controllen = CMSG_SPACE(number * sizeof(int));
            auto* header = CMSG_FIRSTHDR(&message);
            header->cmsg_len = CMSG_LEN(number * sizeof(int));
            header->cmsg_level = SOL_SOCKET;
            header->cmsg_type = SCM_RIGHTS;
            memcpy(CMSG_DATA(header), descriptors, number * sizeof(int));
        }
        check(sendmsg(sockets[0], &message, MSG_NOSIGNAL) == ssize_t(length),
              "send bad pool offer");
        if (extra >= 0) {
            close(extra);
        }
        server.reset(); // Only transport/received references can now keep these objects alive.
        Setup requested{SetupKind::hello, {701, 0}, 2, 8192, Transport::shared}, ignored{};
        check(receive_pool_offer(sockets[1], requested, ignored, client) == -1 && errno == EINVAL &&
                  !client.size(),
              "reject malformed or overprivileged pool offer");
        close(sockets[0]);
        close(sockets[1]);
        check(wired_objects() == baseline, "bad setup releases all object references");
    }
    // Grant space for precisely one 2 x 8-KiB backing, including its metadata.
    const auto used = wired_setting("vm.wired_shm_pages_used");
    const int probe = tunix_shm_create(2 * 8192, O_CLOEXEC);
    check(probe >= 0, "measure one wired backing reservation");
    const auto limit = wired_setting("vm.wired_shm_pages_used");
    check(limit > used && !close(probe), "retire reservation probe");
    const auto previous = wired_setting("vm.wired_shm_system_limit", &limit);
    SharedPool failed;
    check(failed.create(2, 8192) == -1 && errno == ENFILE && !failed.size(),
          "partial pool creation rolls back");
    check(wired_objects() == baseline && wired_setting("vm.wired_shm_pages_used") == used,
          "failed second object releases the first reservation");
    wired_setting("vm.wired_shm_system_limit", &previous);
}

unsigned available_descriptors() {
    int held[TU_OPEN_MAX];
    unsigned count = 0;
    while (count < TU_OPEN_MAX) {
        const int fd = fcntl(1, F_DUPFD_CLOEXEC, 3);
        if (fd < 0) {
            check(errno == EMFILE, "descriptor quota boundary");
            break;
        }
        held[count++] = fd;
    }
    check(count < TU_OPEN_MAX, "bounded native descriptor table");
    for (unsigned i = 0; i < count; ++i) {
        close(held[i]);
    }
    return count;
}

void service_startup_limits() {
    // Two worker-quota failures and descriptor exhaustion for each backend,
    // followed by shared-object exhaustion before any worker is started.
    for (unsigned fixture = 0; fixture < 7; ++fixture) {
        const bool shared = fixture >= 3;
        const unsigned admitted = fixture == 6 ? 3 : fixture % 3;
        const pid_t child = fork();
        check(child >= 0, "startup limit child");
        if (!child) {
            // Establish the permanent libc reaper before measuring the baseline.
            // The quota then allows zero or one of the two service workers.
            pthread_t warm;
            check(!pthread_create(
                      &warm, nullptr, [](void*) -> void* { return nullptr; }, nullptr) &&
                      !pthread_join(warm, nullptr),
                  "warm startup quota baseline");
            tunix_task_usage baseline{}, after{};
            check(!tunix_get_task_usage(&baseline), "startup task baseline");
            const unsigned descriptors = available_descriptors();
            const auto objects = wired_objects();
            const int scope = tunix_service_scope(O_CLOEXEC);
            int stop[2];
            check(scope >= 0 && !pipe2(stop, O_CLOEXEC), "startup resources");
            const int listener = tunix_service_listen(
                scope, "startup", SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 4);
            check(listener >= 0, "startup listener");
            int held[TU_OPEN_MAX];
            unsigned count = 0;
            uint64_t previous_budget = 0;
            if (admitted < 2) {
                const rlimit limit{baseline.process_tasks + admitted, RLIM_INFINITY};
                check(!setrlimit(RLIMIT_TUNIX_THREADS, &limit), "limit service worker admission");
            } else if (admitted == 2) {
                // Pipe creation needs two slots; shared setup needs one.
                // Neither failure may publish a worker or retain a descriptor.
                while (count < TU_OPEN_MAX) {
                    const int fd = fcntl(1, F_DUPFD_CLOEXEC, 3);
                    if (fd < 0) {
                        check(errno == EMFILE, "startup descriptor exhaustion");
                        break;
                    }
                    held[count++] = fd;
                }
                check(count && count < TU_OPEN_MAX, "bounded startup descriptor fill");
                if (!shared)
                    close(held[--count]);
            } else {
                const uint64_t deny = 1;
                previous_budget = wired_setting("vm.wired_shm_system_limit", &deny);
            }
            Config config{};
            config.shared_completion_event = shared;
            config.allowed_uid = geteuid();
            Statistics stats{};
            check(run_service(listener, stop[0], config, stats) == (admitted < 2 ? int(EAGAIN)
                                                                    : admitted == 2
                                                                        ? int(EMFILE)
                                                                        : int(ENFILE)) &&
                      stats.workers_started == (admitted < 2 ? admitted : 0) && !stats.accepted &&
                      !stats.remaining.requests && !stats.remaining.bytes &&
                      !stats.remaining.responses,
                  "partial service startup unwinds workers and credits");
            for (unsigned i = 0; i < count; ++i) {
                close(held[i]);
            }
            if (admitted == 3)
                wired_setting("vm.wired_shm_system_limit", &previous_budget);
            check(tunix_service_connect(scope, "startup", SOCK_NONBLOCK) == -1 && errno == ENOENT,
                  "failed startup retires published listener");
            close(stop[0]);
            close(stop[1]);
            close(scope);
            check(available_descriptors() == descriptors && wired_objects() == objects &&
                      !tunix_get_task_usage(&after) &&
                      after.process_tasks == baseline.process_tasks &&
                      after.process_bytes == baseline.process_bytes,
                  "startup restores descriptor and charged task baselines");
            _exit(0);
        }
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
              "join startup quota child");
    }
    printf("userspace: service startup quota rollback passed\n");
}

void shared_setup_failures() {
    const auto objects = wired_objects();
    const unsigned descriptors = available_descriptors();
    // Real objects, mappings and attenuation precede the injected syscall-style
    // failure. In particular second-map failure must unmap the first alias.
    for (unsigned stage = 1; stage <= 8; ++stage) {
        SharedPool pool;
        pool_test_fail_after(stage);
        check(pool.create(2, 8192) == -1 && errno == ENOMEM && !pool.size() &&
                  pool.descriptor(0) == -1 && pool.descriptor(1) == -1,
              "injected pool creation rollback");
        pool_test_fail_after(0);
        check(wired_objects() == objects && available_descriptors() == descriptors,
              "creation rollback releases descriptors and mapping/object references");
        check(!pool.create(2, 8192), "reuse pool after creation rollback");
    }
    for (unsigned stage = 1; stage <= 2; ++stage) {
        SharedPool source, receiver;
        check(!source.create(2, 8192), "receiver failure source");
        int sockets[2];
        check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets),
              "receiver failure transport");
        Setup offer{SetupKind::offer, {701, 1}, 2, 8192, Transport::shared};
        check(send_pool_offer(sockets[0], offer, source) == ssize_t(setup_size),
              "receiver failure offer");
        source.reset(); // Queued/installed references now own all backing.
        Setup requested{SetupKind::hello, {701, 0}, 2, 8192, Transport::shared}, ignored{};
        pool_test_fail_after(stage);
        check(receive_pool_offer(sockets[1], requested, ignored, receiver) == -1 &&
                  errno == ENOMEM && !receiver.size(),
              "receiver mapping rollback");
        pool_test_fail_after(0);
        close(sockets[0]);
        close(sockets[1]);
        check(wired_objects() == objects && available_descriptors() == descriptors,
              "receiver rollback closes installed descriptors and mapped aliases");
    }
    auto h = start(false, 32, 0, -1, true);
    {
        ServiceClient failed;
        check(failed.connect_shared(h.scope, "reference", h.instance, h.pid) == -1,
              "dispatcher snapshot allocation failure rejects setup");
        ServiceClient healthy;
        open_client(healthy, h);
        RequestToken token;
        RequestResult result{};
        check(!healthy.submit(Operation::counter, nullptr, 0, 8, token) &&
                  !healthy.wait(token, result, wait_deadline()) &&
                  result.state == RequestState::terminal && result.outcome == Outcome::done &&
                  !healthy.release(token),
              "copied peer progresses after shared snapshot allocation failure");
    }
    const auto stats = finish(h);
    check(stats.accepted == 1 && stats.completed == 1 && stats.counter == 1 &&
              wired_objects() == objects && available_descriptors() == descriptors,
          "snapshot failure releases both mapped objects and dispatcher descriptors");
    printf("userspace: service setup failure rollback passed\n");
}

void shared_setup_expiry() {
    const auto baseline = wired_objects();
    auto h = start(false);
    const int fd = tunix_service_connect(h.scope, "reference", SOCK_NONBLOCK | SOCK_CLOEXEC);
    check(fd >= 0, "shared incomplete setup connection");
    Setup requested{SetupKind::hello, {h.instance, 0}, 8, 4097, Transport::shared}, offer{};
    uint8_t bytes[setup_size];
    check(encode_setup(requested, bytes, sizeof(bytes)), "partial shared HELLO");
    send_bytes(fd, bytes, sizeof(bytes));
    ready(fd, POLLIN);
    SharedPool pool;
    check(!receive_pool_offer(fd, requested, offer, pool) && pool.size() == 8 * 8192,
          "shared offer rounds geometry to private page stride");
    // Do not send READY. Peer must close on the absolute setup deadline.
    ready(fd, POLLIN);
    check(recv(fd, bytes, sizeof(bytes), MSG_DONTWAIT) == 0, "shared setup deadline before READY");
    close(fd);
    pool.reset();
    // Finish ensures both peer and service references have quiesced; it must not
    // report any accepted request for an incomplete handshake.
    check(!finish(h).accepted && wired_objects() == baseline,
          "incomplete shared setup retires objects and snapshot storage");
}

void shared_snapshot_and_retention() {
    const auto baseline = wired_objects();
    auto h = start(true);
    SharedPool pool;
    Client raw{};
    raw.fd = connect_shared(h.scope, "reference", h.instance, h.pid, raw.session, pool);
    check(raw.fd >= 0 && pool.size() == max_slots * max_slot_bytes, "shared authenticated setup");
    check(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, pool.descriptor(1), 0) ==
                  MAP_FAILED &&
              errno == EACCES &&
              mprotect(const_cast<uint8_t*>(pool.output(0)), 4096, PROT_READ | PROT_WRITE) == -1 &&
              errno == EACCES,
          "shared output cannot regain write authority");
    check(tunix_shm_add_seals(pool.descriptor(0), TU_SHM_SEAL_WRITE) == -1 && errno == EPERM,
          "client has no seal authority");
    const pid_t writer = fork();
    check(writer >= 0, "output protection child");
    if (!writer) {
        *const_cast<volatile uint8_t*>(pool.output(0)) = 1;
        _exit(95);
    }
    int status;
    check(waitpid(writer, &status, 0) == writer && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGSEGV,
          "actual shared output store faults");
    memset(pool.writable_input(0), 0x37, max_slot_bytes);
    Record request{};
    request.kind = Kind::submit;
    request.identity = raw.session.identity;
    request.key = {1, 1, 0};
    request.code = uint32_t(Operation::transform);
    request.input_size = request.output_size = max_slot_bytes;
    uint8_t bytes[wire_size];
    check(encode_header(request, bytes, sizeof(bytes)), "shared header-only request");
    __atomic_thread_fence(__ATOMIC_RELEASE);
    send_bytes(raw.fd, bytes, sizeof(bytes));
    check(read_byte(h.events) == 1, "shared worker holds private snapshot");
    memset(pool.writable_input(0), 0xa5, max_slot_bytes);
    const uint8_t byte = 1;
    check(write(h.unblock, &byte, 1) == 1, "release snapshot worker");
    check(receive(raw).record.kind == Kind::accepted, "shared ACK");
    const auto terminal = receive(raw).record;
    check(terminal.kind == Kind::terminal && terminal.code == uint32_t(Outcome::done) &&
              terminal.output_size == max_slot_bytes && !terminal.inline_size && !terminal.flags,
          "shared terminal references bounded output without inline data");
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < max_slot_bytes; ++i) {
        check(pool.output(0)[i] == (0x37 ^ 0x5a),
              "post-accept mutation cannot change private snapshot");
    }
    control(raw, Kind::release, request.key);
    close(raw.fd);
    check(finish(h).completed == 1, "shared service retires own references");
    check(wired_objects() == baseline + 2, "retained client pools remain charged");
    auto replacement = start(false);
    SharedPool fresh;
    Session session{};
    const int fd = connect_shared(replacement.scope, "reference", replacement.instance,
                                  replacement.pid, session, fresh);
    check(fd >= 0 && !fresh.input(0)[0] && !fresh.output(0)[0],
          "fresh connection gets zeroed objects");
    pool.writable_input(0)[0] = 0xff;
    check(!fresh.input(0)[0] && pool.output(0)[0] == (0x37 ^ 0x5a),
          "old mappings never retarget new connection storage");
    close(fd);
    finish(replacement);
    check(wired_objects() == baseline + 4, "both retained pool pairs remain charged");
    pool.reset();
    fresh.reset();
    check(wired_objects() == baseline, "last local references restore exact object quota");
}

void shared_client_death() {
    const auto baseline = wired_objects();
    auto h = start(true, 32, 6);
    const pid_t child = fork();
    check(child >= 0, "independent shared client death fork");
    if (!child) {
        close(h.stop);
        close(h.report);
        close(h.events);
        close(h.unblock);
        close(h.resume);
        ServiceClient client;
        open_client(client, h, true);
        close(h.scope);
        RequestToken tokens[3];
        for (auto& token : tokens) {
            check(!client.submit(Operation::counter, nullptr, 0, 8, token),
                  "death-case submission");
        }
        RequestResult result{};
        client.wait(tokens[0], result, wait_deadline());
        _exit(96);
    }
    unsigned observed = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const uint8_t event = read_byte(h.events);
        check(event == 1 || event == 2 || event == 'A', "death-case gates");
        observed |= event == 'A' ? 4 : 1u << (event - 1);
    }
    check(observed == 7, "both workers and queued third request held");
    check(!kill(child, SIGKILL), "kill client with executing and queued work");
    int status;
    check(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "client mapping/descriptor retirement");
    check(read_byte(h.events) == 'X', "service saw EOF before workers resume");
    check(wired_objects() == baseline + 3,
          "executing workers retain both pools and private completion event");
    release_workers(h);
    const auto statistics = finish(h);
    check(statistics.accepted == 3 && statistics.counter == 2 && statistics.completed == 2 &&
              wired_objects() == baseline,
          "client death retires queued work and releases pools after worker quiescence");
}

void inherited_endpoint_lifetime() {
    const auto baseline = wired_objects();
    auto h = start(true, 32, 7);
    int identity[2], command[2];
    check(!pipe2(identity, O_CLOEXEC) && !pipe2(command, O_CLOEXEC), "inherited endpoint fixture");
    const pid_t owner = fork();
    check(owner >= 0, "endpoint owner fork");
    if (!owner) {
        close(identity[0]);
        close(command[1]);
        close(h.stop);
        close(h.report);
        close(h.events);
        close(h.unblock);
        close(h.resume);
        ServiceClient client;
        open_client(client, h, true);
        close(h.scope);
        RequestToken tokens[3];
        for (auto& token : tokens) {
            check(!client.submit(Operation::counter, nullptr, 0, 8, token), "inherited submission");
        }
        const pid_t holder = fork();
        check(holder >= 0, "inherited holder fork");
        if (!holder) {
            close(identity[1]);
            check(read_byte(command[0]) == 1, "wait for original owner retirement");
            RequestToken extra;
            check(!client.submit(Operation::counter, nullptr, 0, 8, extra) &&
                      extra.key.request == 4,
                  "use inherited connection after original owner exit");
            check(read_byte(command[0]) == 2, "release final inherited control reference");
            client.abandon();
            _exit(0);
        }
        check(write(identity[1], &holder, sizeof(holder)) == sizeof(holder), "publish holder PID");
        // Deliberately exit without shutdown: holder owns the same endpoint and pools.
        _exit(0);
    }
    close(identity[1]);
    close(command[0]);
    pid_t holder;
    ready(identity[0], POLLIN);
    check(read(identity[0], &holder, sizeof(holder)) == sizeof(holder),
          "read inherited holder PID");
    close(identity[0]);
    int status;
    check(waitpid(owner, &status, 0) == owner && WIFEXITED(status) && !WEXITSTATUS(status),
          "original owner retired");
    unsigned observed = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const uint8_t event = read_byte(h.events);
        check(event == 1 || event == 2 || event == 'A', "inherited request gates");
        observed |= event == 'A' ? 4 : 1u << (event - 1);
    }
    check(observed == 7, "inherited executing and queued requests");
    uint8_t byte = 1;
    check(write(command[1], &byte, 1) == 1 && read_byte(h.events) == 'L',
          "process death is not endpoint death");
    check(wired_objects() == baseline + 3,
          "inherited pools and live service completion event remain charged");
    byte = 2;
    check(write(command[1], &byte, 1) == 1, "close final inherited owner");
    close(command[1]);
    // This suite runs in init, which adopts the holder when its parent exits.
    check(waitpid(holder, &status, 0) == holder && WIFEXITED(status) && !WEXITSTATUS(status),
          "adopted holder retired");
    check(read_byte(h.events) == 'X', "last endpoint reference publishes EOF");
    release_workers(h);
    const auto statistics = finish(h);
    check(statistics.accepted == 4 && statistics.completed == 2 && statistics.counter == 2 &&
              wired_objects() == baseline,
          "inherited control lifetime and final pool reclamation");
    printf("userspace: service inherited endpoint lifetime passed\n");
}

struct ProgressLoad {
    const Harness* harness;
    bool shared;
    unsigned stop{}, rounds{}, compute{};
};

void* compute_progress(void* pointer) {
    auto& load = *static_cast<ProgressLoad*>(pointer);
    // Independent runnable work: no service calls, sleeps or voluntary yields.
    // Publish once per batch so the counter itself does not dominate execution.
    uint64_t value = 1;
    while (!__atomic_load_n(&load.stop, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; i < 4096; ++i) {
            asm volatile("" : "+r"(value));
            value = value * 6364136223846793005ULL + 1;
        }
        __atomic_add_fetch(&load.compute, 1u, __ATOMIC_RELEASE);
    }
    return nullptr;
}

void* busy_progress(void* pointer) {
    auto& load = *static_cast<ProgressLoad*>(pointer);
    ServiceClient client;
    open_client(client, *load.harness, load.shared);
    uint8_t input[max_inline];
    memset(input, 0x39, sizeof(input));
    do {
        RequestToken tokens[max_slots];
        for (auto& token : tokens) {
            check(!client.submit(Operation::transform, input, sizeof(input), sizeof(input), token),
                  "busy progress submit");
        }
        for (auto token : tokens) {
            RequestResult result{};
            check(!client.wait(token, result, wait_deadline()) &&
                      result.state == RequestState::terminal && result.outcome == Outcome::done &&
                      result.size == sizeof(input),
                  "busy progress completion");
            for (unsigned i = 0; i < result.size; ++i) {
                check(result.data[i] == (0x39 ^ 0x5a), "busy progress output");
            }
            check(!client.release(token), "busy progress release");
        }
        __atomic_add_fetch(&load.rounds, 1u, __ATOMIC_RELEASE);
    } while (!__atomic_load_n(&load.stop, __ATOMIC_ACQUIRE));
    return nullptr;
}

void mixed_client_progress(bool shared) {
    auto h = start(false);
    ProgressLoad load{&h, shared};
    pthread_t busy, compute;
    check(!pthread_create(&busy, nullptr, busy_progress, &load) &&
              !pthread_create(&compute, nullptr, compute_progress, &load),
          "fixed progress participants");
    uint64_t sparse = 0;
    {
        ServiceClient client;
        open_client(client, h, shared);
        const uint64_t deadline = wait_deadline();
        // Keep the busy client active until sparse work has completed and both
        // other participants have progressed during this observation interval.
        const unsigned initial_rounds = __atomic_load_n(&load.rounds, __ATOMIC_ACQUIRE);
        const unsigned initial_compute = __atomic_load_n(&load.compute, __ATOMIC_ACQUIRE);
        do {
            check(monotonic_ns() < deadline, "bounded mixed-client progress");
            RequestToken token;
            check(!client.submit(Operation::counter, nullptr, 0, sizeof(uint64_t), token),
                  "sparse progress submit");
            RequestResult result{};
            check(!client.wait(token, result, deadline) && result.state == RequestState::terminal &&
                      result.outcome == Outcome::done && result.size == sizeof(uint64_t),
                  "sparse progress completion");
            uint64_t counter;
            memcpy(&counter, result.data, sizeof(counter));
            check(counter == ++sparse, "sparse progress counter");
            check(!client.release(token), "sparse progress release");
        } while (sparse < 16 || __atomic_load_n(&load.rounds, __ATOMIC_ACQUIRE) == initial_rounds ||
                 __atomic_load_n(&load.compute, __ATOMIC_ACQUIRE) == initial_compute);
    }
    __atomic_store_n(&load.stop, 1u, __ATOMIC_RELEASE);
    check(!pthread_join(busy, nullptr) && !pthread_join(compute, nullptr),
          "join progress participants");
    const auto statistics = finish(h);
    const uint64_t expected = uint64_t(load.rounds) * max_slots + sparse;
    check(statistics.accepted == expected && statistics.completed == expected &&
              statistics.counter == sparse && statistics.peak_requests <= max_slots + 1,
          "mixed-client accounting and bounded outstanding work");
}

void shared_bulk_clients() {
    auto h = start(false);
    pid_t children[connection_limit];
    for (auto& child : children) {
        child = fork();
        check(child >= 0, "shared bulk client fork");
        if (!child) {
            close(h.stop);
            close(h.report);
            close(h.events);
            close(h.unblock);
            close(h.resume);
            {
                ServiceClient client;
                open_client(client, h, true);
                close(h.scope);
                auto* input = static_cast<uint8_t*>(malloc(max_slot_bytes));
                check(input != nullptr, "bounded bulk input scratch");
                for (unsigned round = 0; round < 2; ++round) {
                    RequestToken tokens[max_slots];
                    for (unsigned slot = 0; slot < max_slots; ++slot) {
                        memset(input, round * max_slots + slot, max_slot_bytes);
                        check(!client.submit(Operation::transform, input, max_slot_bytes,
                                             max_slot_bytes, tokens[slot]),
                              "shared bulk submission");
                    }
                    for (unsigned slot = 0; slot < max_slots; ++slot) {
                        RequestResult result{};
                        check(!client.wait(tokens[slot], result, wait_deadline()) &&
                                  result.state == RequestState::terminal &&
                                  result.outcome == Outcome::done && result.size == max_slot_bytes,
                              "shared bulk completion");
                        for (unsigned i = 0; i < max_slot_bytes; ++i) {
                            check(result.data[i] == ((round * max_slots + slot) ^ 0x5a),
                                  "shared bulk correlated output");
                        }
                        check(!client.release(tokens[slot]), "shared bulk release");
                    }
                }
                free(input);
            }
            _exit(0);
        }
    }
    for (pid_t child : children) {
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
              "shared client quiescence");
    }
    const auto statistics = finish(h);
    check(statistics.accepted == 64 && statistics.completed == 64 && statistics.peak_requests <= 32,
          "bounded shared bulk accounting");
}

void dependency_admission() {
    auto leaf = start(false);
    const pid_t child = fork();
    check(child >= 0, "dependency admission child");
    if (!child) {
        ServiceClient dependency;
        open_client(dependency, leaf);
        const int scope = tunix_service_scope(O_CLOEXEC);
        int stop[2];
        check(scope >= 0 && !pipe2(stop, O_CLOEXEC), "dependency admission resources");
        const int listener = tunix_service_listen(scope, "bad-path",
                                                  SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 4);
        check(listener >= 0, "dependency admission listener");
        Config config{};
        config.transform_dependency = &dependency;
        config.dependency_path = {2, {{getpid(), config.instance}, {leaf.pid, leaf.instance + 1}}};
        Statistics statistics{};
        check(run_service(listener, stop[0], config, statistics) == EINVAL &&
                  !statistics.workers_started && dependency.descriptor() >= 0 && dependency.idle(),
              "wrong downstream incarnation refused before consuming borrowed client");
        check(tunix_service_connect(scope, "bad-path", SOCK_NONBLOCK) == -1 && errno == ENOENT,
              "invalid composition retires listener");
        RequestToken token;
        RequestResult result{};
        const uint8_t input = 0x2a;
        check(!dependency.submit(Operation::transform, &input, 1, 1, token) &&
                  !dependency.wait(token, result, wait_deadline()) &&
                  result.state == RequestState::terminal && result.outcome == Outcome::done &&
                  result.size == 1 && result.data[0] == (input ^ 0x5a) &&
                  !dependency.release(token),
              "validation failure preserves unused dependency ownership");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "dependency admission cleanup");
    check(finish(leaf).completed == 1, "admission failure has no hidden downstream request");
}

void dependency_execution() {
    const auto baseline = wired_objects();
    for (unsigned scenario = 0; scenario < 6; ++scenario) {
        const bool shared = scenario >= 3;
        const unsigned ending = scenario % 3; // complete, provider death, frontend stop
        {
            auto leaf = start(true, 32, 10);
            auto front = start(true, 32, 9, -1, false, true, &leaf, shared);
            ServiceClient client;
            open_client(client, front, shared);
            RequestToken tokens[max_slots];
            uint8_t input[32];
            for (unsigned i = 0; i < max_slots; ++i) {
                memset(input, i, sizeof(input));
                check(!client.submit(Operation::transform, input, sizeof(input), sizeof(input),
                                     tokens[i]),
                      "pipeline dependent transform");
            }
            for (unsigned i = 0; i < max_slots; ++i)
                check(read_byte(front.events) == 'D', "all continuations admitted without workers");
            unsigned observed = 0;
            for (unsigned i = 0; i < 3; ++i) {
                const auto event = read_byte(leaf.events);
                check(event == 1 || event == 2 || event == 'A', "downstream ownership gates");
                observed |= event == 'A' ? 4 : 1u << (event - 1);
            }
            check(observed == 7, "downstream accepted all requests with both workers held");
            RequestResult result{};
            check(client.wait(tokens[0], result, monotonic_ns() + 1000000) == -1 &&
                      errno == ETIMEDOUT,
                  "local timeout retains dependent request");
            check(!client.cancel(tokens[0]), "cancel executing dependency is not a rollback");

            // All downstream credits are held, but local work/control retain
            // independent capacity. This would deadlock a synchronous worker pool.
            ServiceClient local;
            open_client(local, front, shared);
            RequestToken counter;
            check(!local.submit(Operation::counter, nullptr, 0, 8, counter) &&
                      !local.wait(counter, result, wait_deadline()) &&
                      result.state == RequestState::terminal && result.outcome == Outcome::done,
                  "local worker progresses while every dependency credit is held");
            check(!local.release(counter), "release independent local result");
            RequestToken queued;
            check(!local.submit(Operation::transform, input, sizeof(input), sizeof(input), queued),
                  "accept queued dependency above downstream capacity");
            check(!local.cancel(queued) && !local.wait(queued, result, wait_deadline()) &&
                      result.state == RequestState::terminal &&
                      result.outcome == Outcome::cancelled,
                  "unstarted dependency cancels without downstream publication");
            check(!local.release(queued), "release cancelled dependent request");

            Statistics statistics{};
            if (ending == 1)
                kill_service(leaf);
            else if (ending == 2)
                statistics = finish(front); // Must not wait for the held provider.
            else
                release_workers(leaf);
            for (unsigned i = 0; i < max_slots; ++i) {
                check(!client.wait(tokens[i], result, wait_deadline()),
                      "dependent request resolves");
                if (ending) {
                    check(result.state == RequestState::unknown,
                          "loss/stop preserves unknown accepted effects");
                } else {
                    check(result.state == RequestState::terminal &&
                              result.outcome == Outcome::done && result.size == sizeof(input),
                          "dependent continuation returns output");
                    for (unsigned j = 0; j < sizeof(input); ++j)
                        check(result.data[j] == (i ^ 0x5a), "dependent output snapshot");
                }
                check(!client.release(tokens[i]), "retire dependent client token");
            }
            if (ending == 1) {
                RequestToken unsent;
                check(!local.submit(Operation::transform, input, sizeof(input), sizeof(input),
                                    unsent) &&
                          !local.wait(unsent, result, wait_deadline()) &&
                          result.state == RequestState::terminal &&
                          result.outcome == Outcome::failed && !local.release(unsent),
                      "lost dependency fails new unsubmitted work without reconnect or replay");
            }
            client.abandon();
            local.abandon();
            if (ending != 2)
                statistics = finish(front);
            check(statistics.dependency_submitted == max_slots &&
                      statistics.peak_dependencies == max_slots &&
                      statistics.dependency_unknown == (ending ? max_slots : 0) &&
                      statistics.counter == 1 && statistics.cancelled == 1,
                  "bounded dependency credits, local work and unknown accounting");
            if (ending != 1) {
                if (ending == 2)
                    release_workers(leaf);
                const auto backend = finish(leaf);
                check(backend.accepted == max_slots &&
                          (ending ? backend.completed >= 2 : backend.completed == max_slots),
                      "downstream ownership retires after its workers quiesce");
            }
        }
        check(wired_objects() == baseline, "dependency shutdown restores shared quota");
    }
    printf("userspace: asynchronous service dependencies, cancellation and loss passed\n");
}

}

extern "C" void service_execution_tests() {
    tunix_wait_info info{};
    check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0) &&
              info.version == 1 && info.bytes == sizeof(info),
          "wait capability query");
    const uint64_t usable = tunix_sync_usable_waits();
    const uint64_t required = wait_mode == TUNIX_SYNC_WAITPKG  ? TU_WAIT_WAITPKG
                              : wait_mode == TUNIX_SYNC_MWAITX ? TU_WAIT_MWAITX
                                                               : 0;
    printf("service-execution: wait mode=%s cpus=%u features=0x%llx usable=0x%llx tsc-hz=%llu\n",
           wait_names[wait_mode], unsigned(info.cpus), (unsigned long long)info.features,
           (unsigned long long)usable, (unsigned long long)info.tsc_hz);
    check(!required ||
              (info.cpus >= 2 && info.tsc_hz && (info.features & required) && (usable & required)),
          "required hardware wait qualification");
    // Select while quiescent, before server/client forks. Descendants inherit the
    // mode; worker counters are reset inside each new worker, dispatcher counters
    // just before its loop. Qualification probes cannot satisfy execution totals.
    check(!tunix_sync_set_wait(wait_mode), "select required service wait mode");
    worker_waits = dispatcher_waits = {};
    completion_waits = completion_event_wakes = 0;
    clients_and_setup();
    cancellation_and_pressure();
    shutdown_in_flight();
    completion_enrollment();
    premature_release_pressure();
    client_tokens();
    client_unknown_and_restart();
    client_invalid_replies();
    client_tokens(true);
    client_unknown_and_restart(true);
    shared_setup_rejection();
    service_startup_limits();
    shared_setup_failures();
    shared_setup_expiry();
    shared_snapshot_and_retention();
    shared_client_death();
    inherited_endpoint_lifetime();
    shared_bulk_clients();
    dependency_admission();
    dependency_execution();
    mixed_client_progress(false);
    mixed_client_progress(true);
    printf("userspace: service mixed-client progress passed\n");
    printf("userspace: service shared pools/lifecycle/retention passed\n");
    printf("service-execution: completion-waits=%llu event-wakes=%llu\n",
           (unsigned long long)completion_waits, (unsigned long long)completion_event_wakes);
    check(completion_waits && completion_event_wakes, "real shared completion waits and wakes");
    const uint64_t hardware = worker_waits.hardware_attempts + dispatcher_waits.hardware_attempts;
    const uint64_t pauses = worker_waits.pauses + dispatcher_waits.pauses;
    printf("service-execution: wait mode=%s worker-hardware=%llu dispatcher-hardware=%llu "
           "pauses=%llu worker-parks=%llu dispatcher-parks=%llu\n",
           wait_names[wait_mode], (unsigned long long)worker_waits.hardware_attempts,
           (unsigned long long)dispatcher_waits.hardware_attempts, (unsigned long long)pauses,
           (unsigned long long)worker_waits.waits, (unsigned long long)dispatcher_waits.waits);
    check(!required ||
              (worker_waits.hardware_attempts && dispatcher_waits.hardware_attempts && !pauses),
          "required backend executed in workers and dispatcher without PAUSE fallback");
    check(wait_mode != TUNIX_SYNC_PARK || (!hardware && !pauses),
          "PARK profile avoids brief waits");
    check(wait_mode != TUNIX_SYNC_PAUSE || (!hardware && (info.cpus < 2 || pauses)),
          "PAUSE profile excludes hardware waits");
    event_wait_tests(wait_mode);
    check(!tunix_sync_set_wait(TUNIX_SYNC_AUTO), "restore AUTO after service profile");
    printf("userspace: service wait profile %s passed\n", wait_names[wait_mode]);
    const char done[] = "userspace: bounded service execution passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
