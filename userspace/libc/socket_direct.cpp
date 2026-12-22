// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "socket_direct.hpp"
#include "service_stream_adapter.hpp"
#include <tunix/network_direct.hpp>
#include <tunix/network_receive.hpp>
#include <netinet/in.h>
#include <sys/uio.h>
#include <signal.h>
#include <string.h>
#include <limits.h>
#if TUNIX_NETWORK_BENCHMARK
#include <stdio.h>
#endif

namespace tunix::dispatch {
#if TUNIX_NETWORK_BENCHMARK
// Diagnostic-only thread counter, not a public libc ABI or authority check.
static __thread uint64_t benchmark_direct;

extern "C" uint64_t tunix_network_bench_direct(bool reset) {
    const auto result = benchmark_direct;
    if (reset)
        benchmark_direct = 0;
    return result;
}
#endif
namespace {
namespace wire = network::direct;

struct Wire {
    using Request = wire::Request;
    using Response = wire::Response;
    static constexpr unsigned interface = TU_INTERFACE_NETWORK;
    static constexpr unsigned spin_count = TUNIX_NETWORK_DIRECT_SPINS;

    static void count(Counter) {}
};

using Shared = StreamAdapter<Wire>;

Result unknown(tunix_service_control_page* control, unsigned line) {
#if TUNIX_NETWORK_BENCHMARK
    const auto* request = reinterpret_cast<const wire::Request*>(control->request_address);
    const auto* response = reinterpret_cast<const wire::Response*>(control->response_address);
    dprintf(
        2,
        "network-bench-direct-unknown line=%u member=%llu open=%u request=%u response=%u reply_member=%llu result=%lld errno=%d\n",
        line, (unsigned long long)control->identity, control->open, request ? request->sequence : 0,
        response ? response->sequence : 0, (unsigned long long)(response ? response->identity : 0),
        (long long)(response ? response->result : 0), errno);
#else
    (void)control;
    (void)line;
#endif
    return Result::unknown();
}

bool copy(void* destination, const void* source, size_t size) {
    return !tunix_copy_checked(destination, source, size);
}

// Bulk readers pay for backing on first demand. Cache failed probes per
// thread and binding to keep unsupported or competing readers inexpensive.
Result cached_read(tunix_service_control_page* control, msghdr* header, msghdr& message,
                   const iovec* vectors, size_t total, bool peek) {
    namespace rx = network::receive;
    const auto invoke = [&](unsigned op, unsigned demand) {
        tunix_service_binding b{
            1, sizeof(b), TU_INTERFACE_NETWORK, 0, -1, 0, control->identity, 0, demand, 0};
        const int saved = errno;
        tunix_service_binding_control(op, &b);
        errno = saved;
    };
    auto mapped = __atomic_load_n(&control->receive_data, __ATOMIC_ACQUIRE);
    if (!mapped && total >= rx::page) {
        static __thread uint64_t attempted[16];
        auto& id = attempted[control->identity % 16];
        if (__atomic_exchange_n(&id, control->identity, __ATOMIC_RELAXED) != control->identity) {
            invoke(TU_BINDING_RECEIVE_WINDOW, total > UINT32_MAX ? UINT32_MAX : unsigned(total));
            mapped = __atomic_load_n(&control->receive_data, __ATOMIC_ACQUIRE);
        }
    }
    if (!mapped || !Shared::opened(control))
        return {};
    const auto* h = reinterpret_cast<const rx::Header*>(mapped & ~uint64_t(rx::page - 1));
    auto* cursor = reinterpret_cast<rx::Cursor*>(control->receive_cursor);
    const unsigned pages = mapped % rx::page;
    if (!cursor || pages < 2 || pages > rx::maximum_pages)
        return {};
    auto pos = __atomic_load_n(&cursor->position, __ATOMIC_ACQUIRE);
    if ((pos & rx::busy) || __atomic_load_n(&h->withdrawing, __ATOMIC_SEQ_CST) ||
        pos >= __atomic_load_n(&h->tail, __ATOMIC_ACQUIRE))
        return {};
    if (!__atomic_compare_exchange_n(&cursor->position, &pos, pos | rx::busy, false,
                                     __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        return {};
    const auto start = __atomic_load_n(&h->start, __ATOMIC_ACQUIRE);
    const auto tail = __atomic_load_n(&h->tail, __ATOMIC_ACQUIRE);
    size_t done = 0;
    Result result{};
    if (Shared::opened(control) && !__atomic_load_n(&h->withdrawing, __ATOMIC_SEQ_CST) &&
        start <= pos && pos < tail && tail - start <= rx::capacity(pages)) {
        const size_t count = total < tail - pos ? total : tail - pos;
        const auto* source = rx::payload(h) + (pos - start);
        for (size_t i = 0; i < message.msg_iovlen && done < count; ++i) {
            const auto bytes =
                vectors[i].iov_len < count - done ? vectors[i].iov_len : count - done;
            if (bytes && !copy(vectors[i].iov_base, source + done, bytes))
                break;
            done += bytes;
        }
        message.msg_flags = 0;
        result = Result::completed(
            done == count && copy(header, &message, sizeof(message)) ? long(done) : -EFAULT);
    }
    const auto commit = pos + (!peek && result.value > 0 ? done : 0);
    auto claimed = pos | rx::busy;
    if (!__atomic_compare_exchange_n(&cursor->position, &claimed, commit, false, __ATOMIC_SEQ_CST,
                                     __ATOMIC_RELAXED))
        return Result::unknown();
    if (commit == tail || __atomic_load_n(&h->withdrawing, __ATOMIC_SEQ_CST))
        invoke(TU_BINDING_KICK, 0);
    return result;
}

Result transfer(void* binding, msghdr* header, unsigned flags, bool sending,
                socklen_t* external_length = nullptr, bool descriptor_io = false) {
    auto* control = static_cast<tunix_service_control_page*>(binding);
    if (!control || !Shared::opened(control) ||
        !(control->rights & (sending ? TU_RIGHT_WRITE : TU_RIGHT_READ)))
        return {};
    if (flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL | MSG_PEEK | MSG_TRUNC))
        return {};
    if ((sending && (flags & (MSG_PEEK | MSG_TRUNC))) || (!sending && (flags & MSG_NOSIGNAL)))
        return {};
    const bool stream = control->protocol == 1 || control->protocol == 5;
    const bool ipv6 = control->protocol == 5 || control->protocol == 6;
    if (control->protocol != 1 && control->protocol != 2 && !ipv6)
        return unknown(control, __builtin_LINE());
    if (stream && (flags & MSG_TRUNC))
        return {};

    msghdr h{};
    // Longer vectors take the mediated path before any shared operation is submitted.
    iovec vectors[16]{};
    if (!copy(&h, header, sizeof(h)))
        return Result::completed(-EFAULT);
    if (h.msg_iovlen > sizeof(vectors) / sizeof(*vectors) || h.msg_control || h.msg_controllen)
        return {};
    if (h.msg_iovlen && !copy(vectors, h.msg_iov, h.msg_iovlen * sizeof(iovec)))
        return Result::completed(-EFAULT);
    size_t total = 0;
    for (size_t i = 0; i < h.msg_iovlen; ++i) {
        if (vectors[i].iov_len > size_t(INT64_MAX) - total)
            return {};
        total += vectors[i].iov_len;
    }
    // UDP sends are indivisible; larger datagrams retain the copied broker path.
    if (!stream && total > wire::capacity)
        return {};
    if (descriptor_io && !total)
        return {};
    socklen_t name_length = h.msg_namelen;
    if (external_length && !copy(&name_length, external_length, sizeof(name_length)))
        return Result::completed(-EFAULT);
    if (stream && !sending && total && !h.msg_name && !external_length) {
        const auto cached = cached_read(control, header, h, vectors, total, flags & MSG_PEEK);
        if (!cached.fallback())
            return cached;
    }
    network::socket::Address peer{};
    network::socket::Address6 peer6{};
    if (sending && h.msg_name) {
        if (ipv6) {
            sockaddr_in6 address{};
            if (name_length < sizeof(address))
                return {};
            if (!copy(&address, h.msg_name, sizeof(address)))
                return Result::completed(-EFAULT);
            if (address.sin6_family != AF_INET6)
                return {};
            memcpy(peer6.address, address.sin6_addr.s6_addr, 16);
            memcpy(peer6.port, &address.sin6_port, 2);
            peer6.scope = address.sin6_scope_id;
        } else {
            sockaddr_in address{};
            if (name_length < sizeof(address))
                return {};
            if (!copy(&address, h.msg_name, sizeof(address)))
                return Result::completed(-EFAULT);
            if (address.sin_family != AF_INET)
                return {};
            memcpy(peer.address, &address.sin_addr.s_addr, 4);
            memcpy(peer.port, &address.sin_port, 2);
        }
    }
    auto* request = reinterpret_cast<wire::Request*>(control->request_address);
    auto* response = reinterpret_cast<const wire::Response*>(control->response_address);
    if (!request || !response)
        return unknown(control, __builtin_LINE());
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&request->busy, &expected, 1u, false, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED))
        return {};
    const auto unlock = [&] { __atomic_store_n(&request->busy, 0u, __ATOMIC_RELEASE); };
    auto sequence = __atomic_load_n(&request->sequence, __ATOMIC_ACQUIRE);
    if (sequence > UINT32_MAX - 2) {
        unlock();
        return {};
    }
    // Admission is lazy and process-bound. The lane lock also protects this
    // one-entry cache across competing callers and signal-handler reentry.
    uint8_t* staging = request->data;
    size_t capacity = wire::capacity;
    if (stream && sending && total > capacity && !h.msg_name) {
        if (request->tx_identity != control->identity) {
            tunix_service_binding probe{1,
                                        sizeof(probe),
                                        TU_INTERFACE_NETWORK,
                                        0,
                                        -1,
                                        0,
                                        control->identity,
                                        0,
                                        total > UINT32_MAX ? UINT32_MAX : unsigned(total),
                                        0};
            const int saved = errno;
            const long result = tunix_service_binding_control(TU_BINDING_TRANSMIT_WINDOW, &probe);
            errno = saved;
            request->tx_mapping = result > 0 ? uint64_t(result) : 0;
            request->tx_identity = control->identity;
        }
        if (const auto mapping = request->tx_mapping) {
            const size_t pages = mapping % network::receive::page;
            if (pages && pages <= network::receive::maximum_pages) {
                staging = reinterpret_cast<uint8_t*>(mapping - pages);
                capacity = pages * network::receive::page;
            }
        }
    }
    const bool bulk = staging != request->data;
    const size_t count = total < capacity ? total : capacity;
    wire::Request prepared{};
    prepared.identity = control->identity;
    prepared.operation = sending ? wire::Operation::send : wire::Operation::receive;
    if (bulk)
        prepared.operation = wire::Operation::send_window;
    prepared.flags = flags;
    prepared.size = count;
    prepared.peer = peer;
    prepared.peer6 = peer6;
    prepared.destination = sending && h.msg_name;
    if (sending) {
        prepared.count = bulk              ? 0
                         : stream && count ? (count + wire::chunk_bytes - 1) / wire::chunk_bytes
                                           : 1;
        for (unsigned i = 0, left = count; i < prepared.count; ++i) {
            const unsigned bytes = stream && left > wire::chunk_bytes ? wire::chunk_bytes : left;
            prepared.lengths[i] = bytes;
            left -= bytes;
        }
        size_t offset = 0;
        for (size_t i = 0; i < h.msg_iovlen && offset < count; ++i) {
            const size_t bytes =
                vectors[i].iov_len < count - offset ? vectors[i].iov_len : count - offset;
            if (bytes && !copy(staging + offset, vectors[i].iov_base, bytes)) {
                unlock();
                return Result::completed(-EFAULT);
            }
            offset += bytes;
        }
    }
    // Do not overwrite busy or the published sequence during preparation.
    memcpy(reinterpret_cast<uint8_t*>(request) + 8, reinterpret_cast<const uint8_t*>(&prepared) + 8,
           offsetof(wire::Request, data) - 8);
    request->peer6 = prepared.peer6;
    if (!Shared::opened(control))
        return unknown(control, __builtin_LINE());
    __atomic_store_n(&request->sequence, ++sequence, __ATOMIC_RELEASE);
    if (!Shared::await(control, response, sequence))
        return unknown(control, __builtin_LINE());
    wire::Response result{};
    memcpy(static_cast<void*>(&result), response, offsetof(wire::Response, data));
    result.datagram6 = response->datagram6;
    if (!sending && result.size <= count)
        memcpy(result.data, response->data, result.size);
    if (!Shared::opened(control) || result.sequence != sequence ||
        __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) != sequence ||
        result.result < -4095 || result.reserved || result.identity != control->identity)
        return unknown(control, __builtin_LINE());
    if (result.result < 0) {
        if (result.token || result.size)
            return unknown(control, __builtin_LINE());
        unlock();
        if (result.result == -EAGAIN)
            return {State::rejected_without_effects, 0};
        if (sending && stream && result.result == -EPIPE && !(flags & MSG_NOSIGNAL))
            raise(SIGPIPE);
        return Result::completed(result.result);
    }
    if (sending) {
        if (result.token || result.size || result.result > long(count) ||
            result.completed > prepared.count || (!stream && result.result != long(count)))
            return unknown(control, __builtin_LINE());
        unlock();
        return Result::completed(result.result);
    }
    if (!stream && !result.token && !result.result && !result.size) {
        unlock();
        return Result::completed(0);
    }
    const auto original = ipv6 ? result.datagram6.original_length : result.datagram.original_length;
    const auto datagram_flags = ipv6 ? result.datagram6.flags : result.datagram.flags;
    const auto* reserved = ipv6 ? result.datagram6.peer.reserved : result.datagram.peer.reserved;
    if (!result.token || result.size > count || datagram_flags & ~1u || reserved[0] ||
        reserved[1] ||
        original > (ipv6 ? network::socket::ipv6_udp_payload : network::socket::ipv4_udp_payload) ||
        original < result.size || datagram_flags != unsigned(result.size < original) ||
        result.result != long((flags & MSG_TRUNC) ? original : result.size))
        return unknown(control, __builtin_LINE());
    bool copied = true;
    size_t offset = 0;
    for (size_t i = 0; i < h.msg_iovlen && offset < result.size; ++i) {
        const size_t bytes =
            vectors[i].iov_len < result.size - offset ? vectors[i].iov_len : result.size - offset;
        if (bytes && !copy(vectors[i].iov_base, result.data + offset, bytes)) {
            copied = false;
            break;
        }
        offset += bytes;
    }
    if (copied && h.msg_name) {
        if (ipv6) {
            sockaddr_in6 address{};
            address.sin6_family = AF_INET6;
            memcpy(address.sin6_addr.s6_addr, result.datagram6.peer.address, 16);
            memcpy(&address.sin6_port, result.datagram6.peer.port, 2);
            address.sin6_scope_id = result.datagram6.peer.scope;
            copied = copy(h.msg_name, &address,
                          name_length < sizeof(address) ? name_length : sizeof(address));
            h.msg_namelen = sizeof(address);
        } else {
            sockaddr_in address{};
            address.sin_family = AF_INET;
            memcpy(&address.sin_addr.s_addr, result.datagram.peer.address, 4);
            memcpy(&address.sin_port, result.datagram.peer.port, 2);
            copied = copy(h.msg_name, &address,
                          name_length < sizeof(address) ? name_length : sizeof(address));
            h.msg_namelen = sizeof(address);
        }
        if (copied && external_length)
            copied = copy(external_length, &h.msg_namelen, sizeof(h.msg_namelen));
    }
    h.msg_flags = datagram_flags & 1 ? MSG_TRUNC : 0;
    h.msg_controllen = 0;
    if (copied)
        copied = copy(header, &h, sizeof(h));
    if (!Shared::opened(control))
        return unknown(control, __builtin_LINE());
    memset(static_cast<void*>(&prepared), 0, offsetof(wire::Request, data));
    prepared.identity = control->identity;
    prepared.operation = copied ? wire::Operation::commit : wire::Operation::cancel;
    prepared.token = result.token;
    memcpy(reinterpret_cast<uint8_t*>(request) + 8, reinterpret_cast<const uint8_t*>(&prepared) + 8,
           offsetof(wire::Request, data) - 8);
    __atomic_store_n(&request->sequence, ++sequence, __ATOMIC_RELEASE);
    const bool acknowledged = Shared::await(control, response, sequence);
    const bool accepted = acknowledged && response->identity == control->identity &&
                          response->result == 0 && !response->token && !response->size;
    if (acknowledged)
        unlock();
    if (!copied)
        return accepted ? Result::completed(-EFAULT) : unknown(control, __builtin_LINE());
    // A lost commit cannot cause already delivered bytes to be read twice.
    return Result::completed(result.result);
}

Result scalar(void* binding, void* data, size_t bytes, bool sending) {
    iovec vector{data, bytes};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    return transfer(binding, &message, 0, sending);
}
}

const Adapter socket_adapter{
    Wire::interface, Shared::activate,
    [](void* p) { return Shared::opened(static_cast<tunix_service_control_page*>(p)); },
    [](void* p, void* data, size_t bytes) { return scalar(p, data, bytes, false); },
    [](void* p, const void* data, size_t bytes) {
        return scalar(p, const_cast<void*>(data), bytes, true);
    }};

Result socket_message(int fd, msghdr* message, unsigned flags, bool sending,
                      socklen_t* address_length, bool descriptor_io) {
    const int saved = errno;
    const auto link = binding(fd);
    Result result;
    if (link.adapter == &local_adapter && !address_length)
        result = local_message(link.control, message, flags, sending);
    else if (link.adapter == &socket_adapter)
        result = transfer(link.control, message, flags, sending, address_length, descriptor_io);
#if TUNIX_NETWORK_BENCHMARK
    if (link.adapter == &socket_adapter && result.state == State::completed && result.value >= 0)
        ++benchmark_direct;
#endif
    errno = saved;
    return result;
}
}
