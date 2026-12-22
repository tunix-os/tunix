// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/udp/wire.hpp"
#include "userspace/services/network/udp/bindings.hpp"
#include "userspace/services/network/udp/endpoint.hpp"
#include "userspace/services/network/udp/delivery.hpp"
#include "userspace/services/network/owner_queue.hpp"
#include "userspace/services/network/packet_storage.hpp"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>

namespace {
using namespace network;

void wire_tests() {
    uint8_t bytes[128]{}, payload[17]{};
    for (unsigned i = 0; i < sizeof(payload); ++i)
        payload[i] = uint8_t(i * 37);
    const auto length = udp::encode(0x0a000001, 0x0a000002, 1234, 5678, {payload, sizeof(payload)},
                                    bytes, sizeof(bytes));
    assert(length == 25 && internet::read16(bytes + 6));
    internet::IPv4 ip;
    ip.source = 0x0a000001;
    ip.destination = 0x0a000002;
    ip.protocol = 17;
    ip.payload = {bytes, 128};
    udp::Datagram result;
    assert(udp::decode(ip, result) && result.source == 1234 && result.destination == 5678 &&
           result.payload.size == 17);
    assert(!memcmp(result.payload.data, payload, 17));
    bytes[10] ^= 1;
    assert(!udp::decode(ip, result));
    bytes[10] ^= 1;
    internet::write16(bytes + 6, 0);
    assert(udp::decode(ip, result)); // Optional IPv4 checksum.
    internet::write16(bytes + 4, 7);
    assert(!udp::decode(ip, result));
    internet::write16(bytes + 4, 129);
    assert(!udp::decode(ip, result));
    internet::write16(bytes + 4, 25);
    internet::write16(bytes + 2, 0);
    assert(!udp::decode(ip, result));
    assert(udp::encode(ip.source, ip.destination, 1234, 5678, {nullptr, 0}, bytes, sizeof(bytes)) ==
           8);
    ip.payload = {bytes, 8};
    assert(udp::decode(ip, result) && result.payload.size == 0);
    for (size_t n = 0; n < 8; ++n) {
        ip.payload.size = n;
        assert(!udp::decode(ip, result));
    }
    assert(!udp::encode(ip.source, ip.destination, 1, 0, {payload, 17}, bytes, sizeof(bytes)));
    // Independent pseudoheader checksum oracle, including odd lengths.
    for (size_t n = 0; n <= 17; ++n) {
        auto size =
            udp::encode(ip.source, ip.destination, 1, 2, {payload, n}, bytes, sizeof(bytes));
        uint32_t sum = 0x0a00 + 1 + 0x0a00 + 2 + 17 + uint32_t(size);
        for (size_t i = 0; i < size; ++i)
            sum += uint32_t(bytes[i]) << ((i & 1) ? 0 : 8);
        while (sum >> 16)
            sum = (sum & 65535) + (sum >> 16);
        assert(sum == 65535);
    }
}

void binding_tests() {
    udp::Bindings<4, 8> table(123);
    udp::Binding wildcard{1, 1, 0, 0, 0, 7000, 0, false};
    assert(!table.bind(wildcard, false));
    udp::Binding concrete{1, 2, 1, 0x0a000001, 0, 7000, 0, false};
    assert(table.bind(concrete, false) == EADDRINUSE);
    udp::Binding other_domain{2, 3, 1, 0, 0, 7000, 0, false};
    assert(!table.bind(other_domain, false));
    udp::Binding got;
    assert(table.lookup(1, 0x0a000001, 7000, 0x0a000002, 1000, got) && got.endpoint == 1);
    table.release(wildcard);
    assert(!table.bind(concrete, false));
    table.release(wildcard); // Stale ID cannot withdraw replacement.
    assert(table.lookup(1, 0x0a000001, 7000, 0x0a000002, 1000, got) && got.endpoint == 2);
    assert(table.connect(concrete, 0x0a000002, 1000));
    assert(!table.lookup(1, 0x0a000001, 7000, 0x0a000003, 1000, got));
    assert(table.connect(concrete, 0, 0));
    assert(table.lookup(1, 0x0a000001, 7000, 0x0a000003, 1000, got));
    udp::Binding privileged{1, 4, 0, 0, 0, 80, 0, false};
    assert(table.bind(privileged, false) == EACCES && !table.bind(privileged, true));
    udp::Binding ephemeral{1, 5, 0, 0, 0, 0, 0, false};
    assert(!table.bind(ephemeral, false) && ephemeral.port >= 49152);
    table.release(ephemeral);
    table.release(concrete);
    wildcard.reuse = concrete.reuse = true;
    assert(!table.bind(wildcard, false) && !table.bind(concrete, false));
    assert(table.lookup(1, 0x0a000001, 7000, 0x0a000003, 1000, got) && got.endpoint == 2);
    assert(table.connect(wildcard, 0x0a000003, 1000));
    assert(table.lookup(1, 0x0a000001, 7000, 0x0a000003, 1000, got) && got.endpoint == 1);
    assert(table.lookup(1, 0x0a000001, 7000, 0x0a000004, 1000, got) && got.endpoint == 2);
}

using Pool = runtime::PacketPool<8, 128>;

void offer_tests() {
    Pool pool(99);
    udp::Endpoint<Pool> socket(256);
    uint8_t input[40];
    memset(input, 0x5a, sizeof(input));
    auto first = pool.create(input, sizeof(input));
    assert(first);
    assert(socket.receive(first, 0x0a000001, 123) && !first);
    auto second = pool.create(input, sizeof(input));
    assert(second);
    assert(!socket.receive(second, 0x0a000002, 456) && second);
    assert(!socket.resize(20));
    udp::Offer offer;
    assert(!socket.offer(1, 5, false, false, offer) && offer.truncated && offer.result == 5 &&
           offer.original == 40);
    assert(!memcmp(offer.bytes.data, input, 5));
    udp::Offer competing;
    assert(socket.offer(2, 100, false, false, competing) == EAGAIN);
    assert(!socket.finish(2, true));
    assert(socket.finish(1, false) && socket.records() == 1);
    assert(!socket.offer(3, 0, true, true, offer) && offer.result == 40 && offer.bytes.size == 0);
    assert(socket.finish(3, true) && socket.records() == 1);
    assert(!socket.offer(4, 128, false, false, offer) && offer.result == 40 && !offer.truncated);
    assert(socket.finish(4, true) && !socket.records() && !socket.bytes());
    assert(!socket.finish(4, true));
    assert(!socket.resize(256));
    auto empty = pool.create(nullptr, 0);
    assert(empty && socket.receive(empty, 0x0a000001, 123));
    assert(socket.readable() && !socket.offer(5, 0, false, false, offer) && offer.token == 5 &&
           offer.result == 0);
    assert(socket.finish(5, true) && !socket.readable());
    assert(socket.receive(second, 0x0a000002, 456));
    assert(!socket.offer(6, 1, false, false, offer));
    socket.shutdown(2);
    assert(socket.offered() && socket.records() == 1 && !socket.writable());
    assert(socket.finish(6, false) && !socket.records() && socket.readable());
    offer.token = 999;
    assert(!socket.offer(7, 128, false, false, offer) && !offer.token);
    socket.close();
    pool.collect();
    assert(!pool.live() && pool.available() == 8);
}

void growing_receive_queue() {
    ByteBudget budget(1024 * 1024);
    runtime::PacketStorage pool(budget);
    udp::Endpoint<runtime::PacketStorage> socket;
    for (unsigned i = 1; i <= 96; ++i) {
        auto pin = pool.create(nullptr, 0);
        assert(pin && socket.receive(pin, 0x7f000001, i) && !pin);
    }
    assert(socket.records() == 96 && !socket.bytes());
    assert(!socket.resize(1));
    auto empty = pool.create(nullptr, 0);
    assert(empty && !socket.receive(empty, 0x7f000001, 97) && empty);
    for (unsigned i = 1; i <= 96; ++i) {
        udp::Offer offer;
        assert(!socket.offer(i, 0, false, false, offer) && offer.port == i && !offer.original);
        assert(socket.finish(i, true));
    }
    assert(!socket.records() && !socket.readable());
    empty.reset();
    pool.close();
    pool.collect();
    assert(!budget.used());
}

void routed_delivery() {
    Pool pool(333);
    udp::Bindings<4, 8> table(22);
    udp::Binding bound{1, 41, 1, 0x0a000002, 0, 7001, 0, false};
    assert(!table.bind(bound, false));
    runtime::OwnerQueue<udp::Delivery<Pool>, 2> lane;
    uint8_t bytes[32]{}, payload[]{1, 2, 3};
    const auto length = udp::encode(0x0a000001, 0x0a000002, 6000, 7001, {payload, 3}, bytes, 32);
    internet::IPv4 ip;
    ip.protocol = 17;
    ip.source = 0x0a000001;
    ip.destination = 0x0a000002;
    ip.payload = {bytes, length};
    const auto choose = [&](unsigned owner) {
        assert(owner == 1);
        return &lane;
    };
    assert(udp::route(ip, 1, pool, table, choose) == udp::Input::delivered);
    assert(udp::route(ip, 1, pool, table, choose) == udp::Input::delivered);
    assert(udp::route(ip, 1, pool, table, choose) == udp::Input::congested);
    pool.collect();
    assert(pool.live() == 2);
    udp::Delivery<Pool> delivery;
    assert(lane.pop(delivery) && udp::matches(delivery, bound));
    auto changed = bound;
    changed.peer_address = 0x0a000009;
    changed.peer_port = 6000;
    assert(!udp::matches(delivery, changed));
    changed = bound;
    changed.endpoint = 42;
    assert(!udp::matches(delivery, changed));
    udp::Endpoint<Pool> socket;
    assert(socket.receive(delivery.payload, delivery.source, delivery.source_port));
    udp::Offer offer;
    assert(!socket.offer(1, 32, false, false, offer) && offer.bytes.size == 3 &&
           !memcmp(offer.bytes.data, payload, 3));
    assert(socket.finish(1, true));
    lane.close();
    assert(lane.pop(delivery));
    delivery.payload.reset();
    assert(lane.drained());
    table.release(bound);
    assert(udp::route(ip, 1, pool, table, choose) == udp::Input::no_port);
    pool.collect();
    assert(!pool.live() && pool.available() == 8);
}

struct Race {
    udp::Bindings<16, 8> table{4};
    uint32_t ready{}, go{}, wins{};
};

struct Racer {
    Race* race;
    unsigned id;
    int result;
};

void* bind_racer(void* argument) {
    auto& test = *static_cast<Racer*>(argument);
    __atomic_add_fetch(&test.race->ready, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&test.race->go, __ATOMIC_ACQUIRE))
        asm volatile("pause");
    udp::Binding value{1, test.id, test.id, test.id == 1 ? 0u : 0x0a000001u, 0, 8000, 0, false};
    test.result = test.race->table.bind(value, false);
    if (!test.result)
        __atomic_add_fetch(&test.race->wins, 1u, __ATOMIC_RELAXED);
    return nullptr;
}

void concurrent_bind() {
    for (unsigned iteration = 0; iteration < 16; ++iteration) {
        Race race;
        Racer args[]{{&race, 1, 0}, {&race, 2, 0}};
        pthread_t threads[2];
        for (unsigned i = 0; i < 2; ++i)
            assert(!pthread_create(&threads[i], nullptr, bind_racer, &args[i]));
        while (__atomic_load_n(&race.ready, __ATOMIC_ACQUIRE) != 2)
            asm volatile("pause");
        __atomic_store_n(&race.go, 1u, __ATOMIC_RELEASE);
        for (auto thread : threads)
            assert(!pthread_join(thread, nullptr));
        assert(race.wins == 1);
        assert((args[0].result == 0 && args[1].result == EADDRINUSE) ||
               (args[1].result == 0 && args[0].result == EADDRINUSE));
    }
}
}

extern "C" int tunix_network_udp_test() {
    wire_tests();
    binding_tests();
    routed_delivery();
    offer_tests();
    growing_receive_queue();
    concurrent_bind();
    puts("network UDP: wire, bind shards and receive offers passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_udp_test();
}
#endif
