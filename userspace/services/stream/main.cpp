#include "../build_version.hpp"
#include <tunix.h>
#include <tunix/service.h>
#include <tunix/stream_service.h>
#include <poll.h>
#include <string.h>
#include <stdio.h>
#include "buffer.hpp"

namespace {
service::stream::Buffer bytes;

struct Client {
    uint64_t identity = 0;
    const tunix_service_control_page* control = nullptr;
    const tunix_stream_request_page* request = nullptr;
    tunix_stream_response_page* response = nullptr;
    uint32_t sequence = 0;
} clients[32];
#if TUNIX_STREAM_TEST
Client delayed;
bool refused_detach = false;
#endif

uint64_t now() {
    timespec value{};
    clock_gettime(CLOCK_MONOTONIC, &value);
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

void handle(uint64_t owner, tunix_stream_message& m) {
    m.result = -EINVAL;
    if (m.size > TU_STREAM_TRANSFER || m.reserved)
        return;
    switch (m.operation) {
    case TU_STREAM_WRITE:
        if (!m.size) {
            m.result = 0;
            break;
        }
        m.result = bytes.write(m.data, m.size);
        if (!m.result)
            m.result = -EAGAIN;
        break;
    case TU_STREAM_READ: {
        service::stream::Buffer::Delivery delivery;
        if (!m.size)
            break;
        if (!bytes.begin(owner, m.size, now(), delivery)) {
            m.result = -EAGAIN;
            break;
        }
        m.result = m.size = delivery.size;
        m.token = delivery.token;
        memcpy(m.data, delivery.data, delivery.size);
        break;
    }
    case TU_STREAM_ACK:
        if (!m.size && m.argument <= 1)
            m.result = bytes.ack(owner, m.token, m.argument) ? 0 : -EINVAL;
        break;
    }
}

bool publish(unsigned operation, tunix_stream_message& m) {
    m.readable = bytes.readable();
    m.writable = bytes.writable();
    return !tunix_stream_service(operation, &m);
}

bool direct() {
    bool progress = bytes.expire(now());
    for (auto& c : clients) {
        if (!c.identity || !__atomic_load_n(&c.control->open, __ATOMIC_ACQUIRE))
            continue;
        const auto sequence = __atomic_load_n(&c.request->sequence, __ATOMIC_ACQUIRE);
        if (sequence == c.sequence)
            continue;
        // Snapshot peer-writable metadata once; only bounded lengths reach memcpy.
        tunix_stream_message m{};
        m.operation = c.request->operation;
        m.size = c.request->size;
        m.token = c.request->token;
        m.argument = c.request->argument;
        m.reserved = c.request->reserved;
        const bool allowed =
            m.operation == TU_STREAM_READ ? c.control->rights & TU_RIGHT_READ
            : m.operation == TU_STREAM_WRITE
                ? c.control->rights & TU_RIGHT_WRITE
                : m.operation == TU_STREAM_ACK && (c.control->rights & TU_RIGHT_READ);
        if (sequence != c.sequence + 1 || !sequence)
            m.result = -EINVAL;
        else if (!allowed)
            m.result = -EPERM;
        else if (m.size > TU_STREAM_TRANSFER || m.reserved)
            m.result = -EINVAL;
        else {
            if (m.operation == TU_STREAM_WRITE)
                memcpy(m.data, c.request->data, m.size);
            handle(c.identity, m);
        }
        c.response->result = m.result;
        c.response->size = m.result > 0 ? unsigned(m.result) : 0;
        c.response->token = m.token;
        c.response->argument = 0;
        if (m.operation == TU_STREAM_READ && m.result > 0)
            memcpy(c.response->data, m.data, unsigned(m.result));
        c.sequence = sequence;
        __atomic_store_n(&c.response->sequence, sequence, __ATOMIC_RELEASE);
        progress = true;
    }
    // Kernel poll state follows direct consumption too. Notify after publishing
    // response bytes, so a parked client cannot wake before its sequence exists.
    tunix_stream_message state{};
    return !progress || publish(TU_STREAM_WAKE, state);
}
}

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "stream-srv"))
        return 0;
    if (argc != 3 || strcmp(argv[1], "--service-provider") ||
        tunix_service_role() != TU_ROLE_STREAM)
        return 77;
    if (tunix_stream_service(TU_STREAM_BIND, nullptr))
        return 1;
    if (write(5, "\1", 1) != 1)
        return 2;
    close(5);
    for (;;) {
        pollfd stop{4, POLLIN | POLLHUP, 0};
        if (poll(&stop, 1, 0) > 0)
            return 0;
        if (!direct())
            return 3;
        tunix_stream_message m{};
        if (tunix_stream_service(TU_STREAM_NEXT, &m)) {
            if (errno == EAGAIN || errno == EINTR)
                continue;
            return 4;
        }
        if (m.operation == TU_STREAM_ATTACH) {
            m.result = -EINVAL;
            tunix_stream_attachment mapping{};
            if (m.token >= 2 && m.size == sizeof(mapping)) {
                memcpy(&mapping, m.data, sizeof(mapping));
                const auto* control =
                    reinterpret_cast<const tunix_service_control_page*>(mapping.control);
                if (control->identity == m.token) {
#if TUNIX_STREAM_TEST
                    if (delayed.identity) {
                        // Deliberately retain a pointer after an unconfirmed
                        // detach. New enrollment must never reuse these VAs.
                        if (delayed.control->open || delayed.response->sequence ||
                            uintptr_t(delayed.response) == mapping.response)
                            return 12;
                        delayed.response->data[0] = 0xa5;
                        delayed = {};
                        // The helper has no service role or bindings. Its exit
                        // must not acquire our policy gate while this ATTACH
                        // caller holds it and waits for this worker's reply.
                        const auto child = fork();
                        if (!child)
                            _exit(0);
                        int status;
                        if (child < 0 || waitpid(child, &status, 0) != child || status)
                            return 13;
                        constexpr char evidence[] =
                            "stream-srv: uncertain detach inert reservations passed\n";
                        write(1, evidence, sizeof(evidence) - 1);
                    }
#endif
                    m.result = -ENOSPC;
                    for (auto& c : clients)
                        if (!c.identity) {
                            c = {
                                m.token, control,
                                reinterpret_cast<const tunix_stream_request_page*>(mapping.request),
                                reinterpret_cast<tunix_stream_response_page*>(mapping.response), 0};
                            m.result = 0;
                            break;
                        }
                }
            }
        } else if (m.operation == TU_STREAM_DETACH) {
            bytes.detach(m.token);
            m.result = 0;
            for (auto& c : clients)
                if (c.identity == m.token) {
#if TUNIX_STREAM_TEST
                    if (!refused_detach) {
                        delayed = c;
                        refused_detach = true;
                        m.result = -EAGAIN;
                    }
#endif
                    c = {};
                }
        } else
            handle(1, m); // Reserved identity of the serialized mediated reader.
        if (!publish(TU_STREAM_REPLY, m))
            return 5;
    }
}
