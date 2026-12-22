// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/owner_lane.hpp"
#include "userspace/services/network/owner_timers.hpp"
#include "userspace/services/network/packet_pool.hpp"
#include "userspace/services/network/packet_storage.hpp"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>

using Pool = network::runtime::PacketPool<8, 256>;
using Lane = network::runtime::OwnerLane<Pool::Pin, 8>;
using Timers = network::runtime::OwnerTimers<Lane::Record, 8>;

namespace {
void adaptive_packets() {
    using Storage = network::runtime::PacketStorage;
    network::ByteBudget budget(1024 * 1024);
    unsigned wakes = 0;
    Storage storage(
        budget,
        [](void* context) {
            __atomic_add_fetch(static_cast<unsigned*>(context), 1, __ATOMIC_RELAXED);
        },
        &wakes);
    assert(!budget.used());
    Storage::Pin small[320];
    for (unsigned i = 0; i < sizeof(small) / sizeof(*small); ++i) {
        const auto byte = uint8_t(i);
        small[i] = storage.create(&byte, 1);
        assert(small[i]);
    }
    auto jumbo = storage.build(UINT16_MAX + 40, [](uint8_t* bytes, unsigned size) {
        memset(bytes, 0xa5, size);
        return true;
    });
    assert(jumbo && jumbo.size() == UINT16_MAX + 40 && jumbo.data()[UINT16_MAX + 39] == 0xa5);
    assert(!storage.build(UINT16_MAX + 41, [](uint8_t*, unsigned) { return true; }));
    const auto charged = budget.used();
    budget.limit(charged);
    assert(!storage.create("x", 1) && budget.used() == charged);

    pthread_t remote;
    const auto retire = [](void* value) -> void* {
        auto* pins = static_cast<Storage::Pin*>(value);
        for (unsigned i = 0; i < 320; i += 2) {
            assert(pins[i].size() == 1 && pins[i].data()[0] == uint8_t(i));
            pins[i].reset();
        }
        return nullptr;
    };
    assert(!pthread_create(&remote, nullptr, retire, small));
    for (unsigned i = 1; i < 320; i += 2)
        small[i].reset();
    assert(!pthread_join(remote, nullptr) && wakes == 1 && storage.live() == 1);
    storage.collect();
    const auto retained = budget.used();
    auto reused = storage.create("y", 1);
    assert(reused && reused.data()[0] == 'y' && budget.used() == retained);

    struct Drain {
        Storage::Pin* pins;
        unsigned complete{};
    } drain{small};

    budget.limit(1024 * 1024);
    for (auto& pin : small) {
        pin = storage.create("x", 1);
        assert(pin);
    }
    const auto remote_drain = [](void* context) -> void* {
        auto& drain = *static_cast<Drain*>(context);
        for (unsigned i = 0; i < 320; ++i) {
            assert(drain.pins[i].data()[0] == 'x');
            drain.pins[i].reset();
        }
        __atomic_store_n(&drain.complete, 1u, __ATOMIC_RELEASE);
        return nullptr;
    };
    assert(!pthread_create(&remote, nullptr, remote_drain, &drain));
    do {
        storage.collect();
    } while (!__atomic_load_n(&drain.complete, __ATOMIC_ACQUIRE));
    assert(!pthread_join(remote, nullptr) && storage.live() == 2);

    budget.limit(0);
    storage.collect();
    assert(!storage.available() && !storage.create("z", 1));
    assert(jumbo.data()[0] == 0xa5 && reused.data()[0] == 'y');
    storage.close();
    jumbo.reset();
    reused.reset();
    storage.collect();
    assert(!storage.live() && !budget.used());
}

void datagram_send_credit() {
    network::ByteBudget memory(1024 * 1024);
    network::runtime::PacketStorage storage(memory);
    auto delayed = storage.create("x", 1);
    auto next = storage.create("y", 1);
    assert(delayed && next);
    {
        network::runtime::PacketSendBudget sender;
        sender.limit(1);
        assert(!delayed.account(sender) && !sender.writable());
        assert(next.account(sender) == EAGAIN);
        delayed.reset();
        assert(sender.writable() && !next.account(sender));
        // Retirement after socket destruction must not touch the socket.
    }
    next.reset();
    storage.close();
    storage.collect();
    assert(!storage.live() && !memory.used());
}

void queues() {
    network::runtime::OwnerQueue<unsigned, 4> queue(UINT64_MAX - 1);
    for (unsigned i = 0; i < 4; ++i) {
        auto value = i;
        assert(queue.push(value));
    }
    unsigned value = 55;
    assert(!queue.push(value) && value == 55);
    queue.close();
    assert(!queue.drained());
    for (unsigned i = 0; i < 4; ++i) {
        assert(queue.pop(value));
        assert(value == i);
    }
    assert(queue.drained() && !queue.pop(value) && !queue.push(value));
}

void packets() {
    Pool pool(1), foreign(2);
    const uint8_t byte = 42;
    auto original = pool.create(&byte, 1);
    auto key = original.key();
    assert(original && pool.publish(original));
    assert(!foreign.lookup(key));
    auto delayed = pool.lookup(key);
    assert(delayed && pool.withdraw(key) && !pool.withdraw(key) && !pool.lookup(key));
    original.reset();
    assert(pool.live() == 1 && delayed.data()[0] == byte);
    delayed.reset();
    assert(pool.live() == 0 && pool.available() == 7);
    pool.collect();
    assert(pool.available() == 8);
    auto fresh = pool.create(&byte, 1);
    assert(fresh.key().slot == key.slot && fresh.key().generation != key.generation);
    assert(!pool.lookup(key));
    Pool::Pin all[7];
    for (auto& pin : all) {
        pin = pool.create(&byte, 1);
        assert(pin);
    }
    assert(!pool.create(&byte, 1));
    assert(pool.publish(fresh));
    pool.close();
    assert(!pool.lookup(fresh.key()) && !pool.create(&byte, 1));
    fresh.reset();
    for (auto& pin : all)
        pin.reset();
    pool.collect();
    assert(!pool.live() && pool.available() == 8);
}

void returned_credit_notification() {
    struct State {
        Pool* pool;
        unsigned calls;
    } state{};

    Pool pool(
        9,
        [](void* p) {
            auto& state = *static_cast<State*>(p);
            // Reentering metadata inspection would deadlock if release notified
            // while holding the pool mutex. Recycling still belongs to the owner.
            assert(!state.pool->live() && state.pool->available() == 7);
            ++state.calls;
        },
        &state);
    state.pool = &pool;
    auto pin = pool.create(nullptr, 0);
    assert(pin && pool.publish(pin));
    auto other = pool.lookup(pin.key());
    assert(pool.withdraw(pin.key()) && !state.calls);
    pin.reset();
    assert(!state.calls);
    pthread_t thread;
    assert(!pthread_create(
        &thread, nullptr,
        [](void* p) -> void* {
            static_cast<Pool::Pin*>(p)->reset();
            return nullptr;
        },
        &other));
    assert(!pthread_join(thread, nullptr) && state.calls == 1);
    pool.collect();
    assert(pool.available() == 8);
    for (unsigned by_close = 0; by_close < 2; ++by_close) {
        auto published = pool.create(nullptr, 0);
        const auto key = published.key();
        assert(pool.publish(published));
        published.reset(); // Publication is now the final owning reference.
        if (by_close)
            pool.close();
        else
            assert(pool.withdraw(key));
        assert(state.calls == 2 + by_close);
        pool.collect();
    }
}

void batched_credit_return() {
    unsigned wakes = 0;
    Pool pool(11, [](void* p) { ++*static_cast<unsigned*>(p); }, &wakes);
    Pool::Pin pins[8];
    for (unsigned pass = 1; pass <= 2; ++pass) {
        for (auto& pin : pins) {
            pin = pool.create(nullptr, 0);
            assert(pin);
        }
        for (auto& pin : pins)
            pin.reset();
        assert(wakes == pass && !pool.available());
        pool.collect();
        assert(pool.available() == 8);
    }
}

void timers() {
    network::runtime::OwnerTimers<unsigned, 8> timers;
    decltype(timers)::Ticket tickets[8];
    for (unsigned i = 0; i < 8; ++i) {
        unsigned value = i;
        assert(timers.arm(80 - i * 10, value, tickets[i]));
    }
    unsigned value = 123;
    decltype(timers)::Ticket unused;
    assert(!timers.arm(0, value, unused) && value == 123);
    assert(timers.cancel(tickets[3], value) && value == 3);
    assert(!timers.cancel(tickets[3], value));
    assert(timers.arm(UINT64_MAX, value, unused));
    assert(!timers.cancel(tickets[3], value));
    uint64_t deadline;
    assert(!decltype(timers)::after(UINT64_MAX - 1, 2, deadline));
    assert(decltype(timers)::after(UINT64_MAX - 1, 1, deadline) && deadline == UINT64_MAX);
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned expected = 7 - i;
        if (expected == 3)
            continue;
        assert(timers.pop_due(80, value) && value == expected);
    }
    assert(!timers.pop_due(79, value)); // Regressing virtual time is rejected.
    assert(timers.next(deadline) && deadline == UINT64_MAX);
    assert(timers.pop_due(UINT64_MAX, value) && !timers.next(deadline));
    assert(timers.arm(0, value, unused));
    timers.stop();
    assert(!timers.arm(0, value, unused));
    assert(timers.drain(value) && !timers.drain(value));
}

void credits() {
    network::runtime::OwnerLane<unsigned, 4> lane;
    decltype(lane)::Record records[4];
    for (unsigned i = 0; i < 4; ++i) {
        auto value = i;
        assert(lane.submit(value));
    }
    unsigned value = 99;
    assert(!lane.submit(value) && value == 99);
    for (auto& record : records)
        assert(lane.claim(record));
    lane.close();
    assert(!lane.finish());
    for (unsigned i = 4; i; --i) {
        assert(lane.complete(records[i - 1]));
        assert(!lane.complete(records[i - 1]));
    }
    assert(lane.finish() && !lane.drained());
    for (unsigned i = 4; i; --i) {
        assert(lane.collect(value) && value == i - 1);
    }
    assert(lane.credits() == 4 && lane.drained());
}

void timer_model() {
    using Heap = network::runtime::OwnerTimers<unsigned, 8>;
    Heap heap;
    Heap::Ticket tickets[8]{};
    bool live[8]{};
    uint64_t expiry[8]{};
    unsigned values[8]{}, serial = 0, random = 1234567;
    uint64_t now = 0;
    for (unsigned step = 0; step < 10000; ++step) {
        random = random * 1664525u + 1013904223u;
        const unsigned op = (random >> 16) % 3;
        unsigned value = ++serial;
        if (op == 0) {
            Heap::Ticket ticket;
            auto deadline = now + (random & 31);
            const bool admitted = heap.arm(deadline, value, ticket);
            unsigned count = 0;
            for (bool occupied : live)
                count += occupied;
            assert(admitted == (count < 8));
            if (admitted) {
                assert(!live[ticket.slot]);
                live[ticket.slot] = true;
                tickets[ticket.slot] = ticket;
                expiry[ticket.slot] = deadline;
                values[ticket.slot] = serial;
            }
        } else if (op == 1) {
            auto slot = random & 7;
            const bool cancelled = heap.cancel(tickets[slot], value);
            assert(cancelled == live[slot]);
            if (cancelled) {
                assert(value == values[slot]);
                live[slot] = false;
            }
        } else {
            now += random & 3;
            unsigned best = 8;
            for (unsigned i = 0; i < 8; ++i)
                if (live[i] && (best == 8 || expiry[i] < expiry[best]))
                    best = i;
            const bool due = best != 8 && expiry[best] <= now;
            assert(heap.pop_due(now, value) == due);
            if (due) {
                assert(value == values[best]);
                live[best] = false;
            }
        }
    }
    heap.stop();
    unsigned value;
    while (heap.drain(value)) {
    }
    assert(!heap.size());
}

void pending_shutdown() {
    Pool pool(99);
    Lane lane;
    Timers timers;
    for (unsigned i = 0; i < 8; ++i) {
        uint8_t byte = uint8_t(i);
        auto pin = pool.create(&byte, 1);
        assert(pin && lane.submit(pin));
        Lane::Record record;
        Timers::Ticket ticket;
        assert(lane.claim(record) && timers.arm(UINT64_MAX, record, ticket));
    }
    assert(!pool.available() && !lane.credits());
    lane.close();
    pool.close();
    timers.stop();
    assert(!lane.finish());
    Lane::Record record;
    // No callback or allocation is needed to retire all accepted work at OOM.
    while (timers.drain(record))
        assert(lane.complete(record));
    assert(lane.finish());
    Pool::Pin pin;
    while (lane.collect(pin))
        pin.reset();
    pool.collect();
    assert(lane.drained() && lane.credits() == 8 && !pool.live() && pool.available() == 8);
}

struct Gate {
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
    unsigned arrived{};
    unsigned expected{2};
    bool released{};

    void arrive() {
        pthread_mutex_lock(&mutex);
        ++arrived;
        pthread_cond_broadcast(&condition);
        while (!released)
            pthread_cond_wait(&condition, &mutex);
        pthread_mutex_unlock(&mutex);
    }

    void release() {
        pthread_mutex_lock(&mutex);
        while (arrived != expected)
            pthread_cond_wait(&condition, &mutex);
        released = true;
        pthread_cond_broadcast(&condition);
        pthread_mutex_unlock(&mutex);
    }

    ~Gate() {
        pthread_cond_destroy(&condition);
        pthread_mutex_destroy(&mutex);
    }
};

struct Retained {
    Pool& pool;
    Pool::Key key;
    Gate& gate;
};

void* retained_reader(void* opaque) {
    auto& state = *static_cast<Retained*>(opaque);
    auto pin = state.pool.lookup(state.key);
    assert(pin);
    state.gate.arrive();
    assert(pin.data()[0] == 81);
    pin.reset(); // Remote final drop; the owner has already closed publication.
    return nullptr;
}

void lookup_retirement() {
    Pool pool(77);
    uint8_t byte = 81;
    auto builder = pool.create(&byte, 1);
    auto key = builder.key();
    assert(pool.publish(builder));
    builder.reset();
    Gate gate;
    gate.expected = 1;
    Retained state{pool, key, gate};
    pthread_t thread;
    assert(!pthread_create(&thread, nullptr, retained_reader, &state));
    pthread_mutex_lock(&gate.mutex);
    while (!gate.arrived)
        pthread_cond_wait(&gate.condition, &gate.mutex);
    pthread_mutex_unlock(&gate.mutex);
    assert(pool.withdraw(key));
    pool.close();
    assert(!pool.lookup(key) && pool.live() == 1);
    gate.release();
    assert(!pthread_join(thread, nullptr));
    assert(pool.live() == 0 && pool.available() == 7);
    pool.collect();
    assert(pool.available() == 8);
}

struct Worker {
    Lane& lane;
    Gate& start;
    unsigned completed{};
};

void* worker(void* argument) {
    auto& context = *static_cast<Worker*>(argument);
    Timers timers;
    uint64_t now = 0;
    context.start.arrive();
    for (;;) {
        Lane::Record record;
        // A bounded turn: admission and timer processing both get opportunities.
        for (unsigned budget = 0; budget < 4 && context.lane.claim(record); ++budget) {
            assert(record.value && record.value.size() == 1);
            Timers::Ticket ticket;
            const auto delay = uint64_t(record.value.data()[0] % 7);
            assert(timers.arm(now + delay, record, ticket));
        }
        for (unsigned budget = 0; budget < 4 && timers.pop_due(now, record); ++budget) {
            assert(context.lane.complete(record));
            ++context.completed;
        }
        if (context.lane.finish())
            break;
        ++now;
    }
    timers.stop();
    assert(timers.size() == 0);
    return nullptr;
}

void concurrent() {
    Pool pools[2]{Pool(101), Pool(102)};
    Lane lanes[2];
    Gate gate;
    Worker contexts[2]{{lanes[0], gate}, {lanes[1], gate}};
    pthread_t threads[2];
    for (unsigned i = 0; i < 2; ++i)
        assert(!pthread_create(&threads[i], nullptr, worker, &contexts[i]));
    gate.release(); // Both worker threads exist before either processes a packet.
    unsigned submitted[2]{}, collected[2]{};
    constexpr unsigned count = 2000;
    while (collected[0] != count || collected[1] != count) {
        for (unsigned i = 0; i < 2; ++i) {
            auto& pool = pools[i];
            auto& lane = lanes[i];
            Pool::Pin completed;
            if (lane.collect(completed)) {
                assert(completed && completed.key().pool == 101 + i);
                completed.reset();
                ++collected[i];
            }
            pool.collect();
            if (submitted[i] < count) {
                uint8_t byte = uint8_t(submitted[i]);
                auto packet = pool.create(&byte, 1);
                if (packet) {
                    assert(pool.publish(packet));
                    auto lookup = pool.lookup(packet.key());
                    assert(pool.withdraw(packet.key()));
                    packet.reset();
                    if (lane.submit(lookup))
                        ++submitted[i];
                }
            }
        }
    }
    for (auto& lane : lanes)
        lane.close();
    for (unsigned i = 0; i < 2; ++i) {
        assert(!pthread_join(threads[i], nullptr));
        assert(contexts[i].completed == count && lanes[i].drained());
        pools[i].close();
        pools[i].collect();
        assert(!pools[i].live() && pools[i].available() == 8);
    }
}
}

extern "C" int tunix_network_runtime_test() {
    queues();
    packets();
    adaptive_packets();
    datagram_send_credit();
    returned_credit_notification();
    batched_credit_return();
    timers();
    credits();
    lookup_retirement();
    timer_model();
    pending_shutdown();
    concurrent();
    puts("network-runtime: two owners, leases, credits, timers and recovery passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_runtime_test();
}
#endif
