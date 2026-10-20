#include "../services/reference/runtime.hpp"
#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <sys/socket.h>
#include <poll.h>
#include <tunix/sync.h>
#include <stdio.h>

#if TUNIX_SELF_TESTS
namespace {
using namespace service_reference;

constexpr int wait_mode = TUNIX_SERVICE_TEST_WAIT;
constexpr const char* wait_names[]{"auto", "park", "pause", "mwaitx", "waitpkg"};
static_assert(wait_mode >= TUNIX_SYNC_AUTO && wait_mode <= TUNIX_SYNC_WAITPKG);
tunix_sync_stats worker_waits{}, dispatcher_waits{};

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
};

void gate(void* context, Gate stage, Identity identity, Key key) {
    auto& gates = *static_cast<Gates*>(context);
    if (gates.race && gates.race <= 2 && identity.connection == 1 && key.request == 1) {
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
    if (gates.race && gates.race <= 2 &&
        stage == (gates.race == 1 ? Gate::drained : Gate::before_poll)) {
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
    if (!gates.race && stage == Gate::claimed && identity.connection == 1 && key.request <= 2) {
        const uint8_t byte = uint8_t(key.request);
        check(write(gates.events, &byte, 1) == 1, "publish worker gate");
        check(read_byte(gates.unblock) == 1, "release worker gate");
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

Harness start(bool gates_enabled, unsigned request_limit = 32, unsigned race = 0) {
    static uint64_t next_instance = 73;
    const uint64_t instance = next_instance++;
    const int scope = tunix_service_scope(O_CLOEXEC);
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
        const int listener = tunix_service_listen(scope, "reference",
                                                  SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 4);
        check(listener >= 0, "publish reference listener");
        close(scope);
        Config config{};
        config.instance = instance;
        config.allowed_uid = geteuid();
        config.setup_timeout_ms = 500;
        config.budget.requests = request_limit;
        Gates gates{events[1], unblock[0], resume[0], race};
        if (gates_enabled) {
            config.gate = gate;
            config.gate_context = &gates;
        }
        check(!tunix_device_rights_limit(0) && !tunix_cap_enter(), "confine reference service");
        const uint8_t byte = 'R';
        check(write(events[1], &byte, 1) == 1, "listener ready");
        Statistics statistics{};
        check(!run_copied_service(listener, stop[0], config, statistics), "dispatcher return");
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

void send_bytes(int fd, const uint8_t* bytes, size_t size) {
    for (;;) {
        const ssize_t count = send(fd, bytes, size, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (count == ssize_t(size)) {
            return;
        }
        check(count < 0 && (errno == EINTR || errno == EAGAIN), "send complete record");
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

void submit(Client& client, Key key, uint32_t length = max_inline, bool counter = false,
            bool expired = false) {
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
    send_bytes(client.fd, bytes, wire_size + record.inline_size);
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
    // 64 transport records each way, plus the single pending rejection. Keep
    // both queues full while another connection exercises cancellation.
    for (unsigned i = 0; i < 129; ++i) {
        submit(stalled, {i + 1, 1, 0}, 0, true);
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
              statistics.rejected >= 65 && statistics.send_blocked > 0 && statistics.counter == 2,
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
    for (unsigned race = 1; race <= 2; ++race) {
        auto h = start(true, 32, race);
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
    }
    const char done[] = "userspace: service completion enrollment races passed\n";
    write(1, done, sizeof(done) - 1);
}

void premature_release_pressure() {
    auto h = start(true, 32, 3);
    auto client = connect(h);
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
    clients_and_setup();
    cancellation_and_pressure();
    shutdown_in_flight();
    completion_enrollment();
    premature_release_pressure();
    const uint64_t hardware = worker_waits.hardware_attempts + dispatcher_waits.hardware_attempts;
    const uint64_t pauses = worker_waits.pauses + dispatcher_waits.pauses;
    printf("service-execution: wait mode=%s worker-hardware=%llu dispatcher-hardware=%llu "
           "pauses=%llu worker-parks=%llu dispatcher-parks=%llu\n",
           wait_names[wait_mode], (unsigned long long)worker_waits.hardware_attempts,
           (unsigned long long)dispatcher_waits.hardware_attempts, (unsigned long long)pauses,
           (unsigned long long)worker_waits.waits, (unsigned long long)dispatcher_waits.waits);
    check(!required || (worker_waits.hardware_attempts && !pauses),
          "required backend executed in service workers without PAUSE fallback");
    check(wait_mode != TUNIX_SYNC_PARK || (!hardware && !pauses),
          "PARK profile avoids brief waits");
    check(wait_mode != TUNIX_SYNC_PAUSE || (!hardware && (info.cpus < 2 || pauses)),
          "PAUSE profile excludes hardware waits");
    check(!tunix_sync_set_wait(TUNIX_SYNC_AUTO), "restore AUTO after service profile");
    printf("userspace: service wait profile %s passed\n", wait_names[wait_mode]);
    const char done[] = "userspace: bounded service execution passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
