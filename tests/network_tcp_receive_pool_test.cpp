// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/tcp/buffer.hpp"
#include "userspace/services/network/tcp/handoff.hpp"
#include <assert.h>
#include <atomic>
#include <stdio.h>
#include <thread>
#include <vector>

using namespace network::tcp;
using Buffer = ReceiveBuffer<1048576, PooledReceiveStorage<>>;
static_assert(sizeof(Buffer) < 1024); // No per-slot maximum-window payload array.

static_assert(default_receive_budget(0, 4096) == 768 * 1024);
static_assert(default_receive_budget(8ull * 1024 * 1024 * 1024 / 4096, 4096) ==
              768ull * 1024 * 1024);
static_assert(default_receive_budget(64ull * 1024 * 1024 * 1024 / 4096, 4096) ==
              6ull * 1024 * 1024 * 1024);
static_assert(default_receive_budget(UINT64_MAX, 4096) == UINT64_MAX);

static void* fail(size_t) {
    return nullptr;
}

static void bitmap_queries() {
    uint32_t state = 19;
    auto random = [&] {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    };
    for (unsigned capacity : {8u, 16u, 32u, 64u, 128u, 16384u}) {
        std::vector<uint8_t> bits(capacity / 8);
        for (auto& byte : bits)
            byte = uint8_t(random());
        for (unsigned n = 0; n < 1000; ++n) {
            const auto offset = random() % (capacity + 1);
            const auto length = random() % (capacity - offset + 1);
            unsigned first[2]{length, length}, count = 0;
            for (unsigned i = 0; i < length; ++i) {
                const bool set = bits[(offset + i) / 8] & (1u << ((offset + i) % 8));
                if (first[set] == length)
                    first[set] = i;
                count += set;
            }
            assert(ReceiveBitmap::find(bits.data(), capacity, offset, length, false) == first[0]);
            assert(ReceiveBitmap::find(bits.data(), capacity, offset, length, true) == first[1]);
            assert(ReceiveBitmap::count(bits.data(), capacity, offset, length) == count);
        }
    }
}

// Independent byte oracle for shared reassembly logic, including clipped old
// prefixes, duplicates and modular sequence wrap. It does not use bitmap helpers.
static void byte_oracle() {
    ReceiveBuffer<64> receive;
    uint32_t base = UINT32_MAX - 17, state = 7;
    receive.reset(base);
    uint8_t expected[64]{}, filled[64]{}, data[96], output[64];
    auto random = [&] {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    };
    for (unsigned step = 0; step < 20000; ++step) {
        const int start = int(random() % 128) - 32;
        const unsigned length = random() % sizeof(data);
        for (unsigned i = 0; i < length; ++i)
            data[i] = uint8_t(random());
        bool changed = false;
        for (unsigned i = 0; i < length; ++i) {
            const int slot = start + int(i);
            if (slot >= 0 && slot < 64 && !filled[slot]) {
                expected[slot] = data[i];
                filled[slot] = 1;
                changed = true;
            }
        }
        assert(receive.insert(base + uint32_t(start), {data, length}, false) == changed);
        unsigned occupied = 0;
        for (auto bit : filled)
            occupied += bit != 0;
        assert(receive.occupied() == occupied);
        unsigned ready = 0;
        while (ready < 64 && filled[ready])
            ++ready;
        assert(receive.size() == ready && receive.copy(output, sizeof(output)) == ready);
        assert(!memcmp(output, expected, ready));
        const auto consumed = random() % (ready + 1);
        assert(receive.consume(consumed));
        memmove(expected, expected + consumed, 64 - consumed);
        memmove(filled, filled + consumed, 64 - consumed);
        memset(filled + 64 - consumed, 0, consumed);
        base += consumed;
    }
}

static void exhausted_notifications() {
    ReceiveBudget budget(0);
    unsigned notifications = 0;
    ReceivePool pool(budget, [](void* p) { ++*static_cast<unsigned*>(p); }, &notifications);
    for (unsigned i = 0; i < 1000; ++i)
        pool.request(5);
    assert(!notifications && !pool.service());
}

static void refill_accounting() {
    ReceiveBudget budget(3 * sizeof(ReceiveChunk));
    uint64_t now = 100;
    ReceivePool pool(budget, nullptr, &now, [](void* p) { return (*static_cast<uint64_t*>(p))++; });
    pool.request(1);
    now = 150;
    pool.service();
    pool.request(1); // Batch published, but the owner hasn't collected it yet.
    assert(!pool.service() && budget.charged() == sizeof(ReceiveChunk));
    pool.collect();
    assert(pool.refill_max_delay_ns() == 50 && pool.refill_work_ns() == 1);
    pool.trim(0);
    pool.service();
    assert(pool.reclaimed() == 1 && !budget.charged());
}

static void budget_and_retirement() {
    ReceiveBudget budget(4 * sizeof(ReceiveChunk));
    {
        ReceivePool a(budget), b(budget);
        a.request(3);
        a.service();
        a.collect();
        b.request(3);
        b.service();
        b.collect();
        assert(a.cached() == 3 && b.cached() == 1);
        auto* leased = a.take();
        assert(leased && a.borrowed() == 1);
        a.trim(0);
        assert(budget.charged() == 4 * sizeof(ReceiveChunk));
        a.service();
        assert(budget.charged() == 2 * sizeof(ReceiveChunk));
        a.give(leased);
        a.trim(0);
        a.service();
        a.request(1);
        a.service(fail);
        assert(budget.charged() == sizeof(ReceiveChunk));
        // A refill may finish before owner shutdown but remain uncollected.
        a.request(2);
        a.service();
        a.close();
    }
    assert(!budget.charged());
}

static void grow_and_wrap() {
    ReceiveBudget budget(80 * sizeof(ReceiveChunk));
    ReceivePool pool(budget);
    {
        Buffer r(pool);
        assert(!r.window_limit(65535)); // Funding failure cannot create credit.
        pool.service();
        pool.collect();
        assert(r.window_limit(65535));
        r.reset(UINT32_MAX - 100);
        std::vector<uint8_t> data(1048576), output(data.size());
        for (unsigned i = 0; i < data.size(); ++i)
            data[i] = uint8_t(i * 13 + i / 97);
        assert(r.insert(r.next(), {data.data(), 50000}, false));
        assert(r.consume(19001)); // Nonaligned prefix and wrapped wire sequence.
        assert(r.insert(r.next() + 1000, {data.data() + 51000, 10000}, false));
        const auto ack = r.next();
        assert(!r.grow(262144));
        assert(r.window_limit() == 65535 && r.next() == ack);
        assert(r.copy(output.data(), output.size()) == 30999);
        assert(!memcmp(output.data(), data.data() + 19001, 30999));
        pool.service();
        pool.collect();
        assert(r.grow(262144));
        assert(r.next() == ack && r.window_limit() == 262144);
        uint8_t bad[1000]{};
        assert(!r.insert(ack + 1000, {bad, sizeof(bad)}, false)); // First arrival wins.
        assert(r.insert(ack, {data.data() + 50000, 1000}, false));
        assert(r.copy(output.data(), output.size()) == 41999);
        assert(!memcmp(output.data(), data.data() + 19001, 41999));
        assert(r.consume(41999));
        assert(!r.grow(1048576));
        pool.service();
        pool.collect();
        assert(r.grow(1048576));
        // Many complete rotations, with no refiller and no further allocation.
        const auto charged = budget.charged();
        for (unsigned i = 0; i < 100; ++i) {
            assert(r.insert(r.next(), {data.data(), data.size()}, false));
            assert(!r.window());
            assert(r.copy(output.data(), output.size()) == output.size() && output == data);
            assert(r.consume(data.size()));
            assert(r.window() == data.size() && budget.charged() == charged);
        }
        // An offer is a copy, not a borrowed pointer; growth leaves its bytes intact.
        // Retained data outside a proposed smaller extent blocks trim.
        uint8_t tail = 3;
        assert(r.insert(r.next() + 50000, {&tail, 1}, false));
        assert(!r.shrink(32768));
        assert(r.insert(r.next(), {data.data(), 50000}, false));
        assert(r.consume(50001));
        assert(r.shrink(32768) && pool.borrowed() == 3);
        assert(r.insert(r.next(), {data.data(), 12345}, true));
        assert(r.eof() && !r.window());
        assert(r.copy(output.data(), 12345) == 12345);
        r.retire_empty_storage();
        assert(pool.borrowed() == 3); // A final read offer can still be canceled.
        assert(r.consume(12345));
        const auto after_fin = r.next();
        r.retire_empty_storage();
        assert(!pool.borrowed() && r.next() == after_fin && r.eof());
        assert(!r.insert(after_fin - 1, {}, true));
    }
    assert(!pool.borrowed());
    pool.trim(0);
    pool.service();
    assert(!budget.charged());
}

// Compare storage policies under identical overlapping arrivals and prefix
// consumption. This checks chunk rotation/growth independently of wire logic.
static void storage_equivalence() {
    ReceiveBudget budget(80 * sizeof(ReceiveChunk));
    ReceivePool pool(budget);
    pool.request(65);
    pool.service();
    pool.collect();
    Buffer pooled(pool);
    auto* flat = new ReceiveBuffer<1048576>;
    assert(pooled.window_limit(32768) && flat->window_limit(32768));
    pooled.reset(UINT32_MAX - 37);
    flat->reset(UINT32_MAX - 37);
    std::vector<uint8_t> input(20000), a(1048576), b(a.size());
    uint32_t rng = 13;
    auto random = [&] {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return rng;
    };
    for (unsigned n = 0; n < 2000; ++n) {
        if (n == 300 || n == 700 || n == 1200) {
            const auto limit = n == 300 ? 65536u : n == 700 ? 262144u : 1048576u;
            assert(pooled.grow(limit) && flat->grow(limit));
        }
        const auto offset = random() % 30000;
        const auto length = random() % input.size();
        memset(input.data(), n & 255, length);
        const auto start = pooled.next() + offset;
        assert(pooled.insert(start, {input.data(), length}, false) ==
               flat->insert(start, {input.data(), length}, false));
        // Repeatedly fill a hole to make forward progress across chunk edges.
        const auto hole = random() % input.size();
        assert(pooled.insert(pooled.next(), {input.data(), hole}, false) ==
               flat->insert(flat->next(), {input.data(), hole}, false));
        assert(pooled.next() == flat->next() && pooled.window() == flat->window());
        const auto count = pooled.copy(a.data(), a.size());
        assert(count == flat->copy(b.data(), b.size()) && !memcmp(a.data(), b.data(), count));
        Sack sa[4], sb[4];
        const auto blocks = pooled.sacks(sa, 4);
        assert(blocks == flat->sacks(sb, 4));
        for (unsigned i = 0; i < blocks; ++i)
            assert(sa[i].first == sb[i].first && sa[i].last == sb[i].last);
        const auto consumed = random() % (count + 1);
        assert(pooled.consume(consumed) && flat->consume(consumed));
    }
    delete flat;
}

// Concurrent mailbox publication and owner collection, including an in-flight
// refill at close. Only the owner mutates cache/borrow counts and backing bytes.
static void mailbox_race() {
    ReceiveBudget budget(32 * sizeof(ReceiveChunk));
    std::atomic<uint64_t> ticks{};
    ReceivePool pool(budget, nullptr, &ticks, [](void* p) {
        return static_cast<std::atomic<uint64_t>*>(p)->fetch_add(1, std::memory_order_relaxed);
    });
    std::atomic<bool> stop{};
    std::thread helper([&] {
        while (!stop.load()) {
            pool.service();
            std::this_thread::yield();
        }
        pool.service();
    });
    for (unsigned i = 0; i < 10000; ++i) {
        pool.collect();
        if (auto* chunk = pool.take()) {
            memset(chunk->data, 0xa5, sizeof(chunk->data));
            pool.give(chunk);
        }
        pool.trim(2);
        if (pool.cached() < 2)
            pool.request(2 - pool.cached());
        std::this_thread::yield();
    }
    pool.close();
    stop.store(true);
    helper.join();
    // Destructor drains late incoming chunks after the worker is joined.
}

// Grow a rotated ring across both the inline and second-level index
// boundaries. Unavailable index backing must leave old payload intact.
static void wide_window() {
    constexpr unsigned high = 40u << 20;
    using Wide = ReceiveBuffer<(1u << 30), PooledReceiveStorage<>>;
    static_assert(sizeof(Wide) < 1024);
    ReceiveBudget budget(Wide::funding_chunks(high) * sizeof(ReceiveChunk));
    ReceivePool pool(budget);
    Wide r(pool);
    r.reset(UINT32_MAX - 12000);
    assert(!r.window_limit(65535));
    pool.service();
    pool.collect();
    assert(r.window_limit(65535));
    std::vector<uint8_t> data(65535, 0x5c);
    assert(r.insert(r.next(), {data.data(), data.size()}, false));
    assert(r.consume(17000));
    assert(!r.grow(high));
    pool.service();
    pool.collect();
    assert(r.grow(high));
    const uint8_t byte = 0xaf;
    assert(r.insert(r.next() + (36u << 20), {&byte, 1}, false));
    assert(!r.shrink(65535));
    assert(r.consume(48000));
    uint8_t tail[535]{};
    assert(r.copy(tail, sizeof(tail)) == sizeof(tail));
    for (auto b : tail)
        assert(b == 0x5c);
    r.reset(0);
    assert(r.shrink(65535));
    assert(pool.borrowed() == Wide::funding_chunks(65535));
}

static void handoff_bursts() {
    struct Item {
        unsigned seq;
    };

    ReceiveBudget budget(80 * sizeof(ReceiveChunk));
    ReceivePool pool(budget);
    HandoffBacklog<Item> stalled, other;
    pool.request(80);
    assert(pool.service());
    pool.collect();
    for (unsigned i = 0; i < 79; ++i) {
        Item item{i};
        uint8_t byte = i;
        assert(stalled.retain(pool, item, &byte, 1));
    }
    Item item{100};
    uint8_t byte = 100;
    assert(other.retain(pool, item, &byte, 1));
    assert(!stalled.retain(pool, item, &byte, 1));
    assert(!stalled.retry(pool, [](auto&, auto*, auto) { return false; }));
    assert(other.retry(
        pool, [](auto& i, auto* b, auto n) { return i.seq == 100 && n == 1 && *b == 100; }));
    for (unsigned seq = 0; seq < 78; ++seq)
        assert(stalled.retry(
            pool, [&](auto& i, auto* b, auto n) { return i.seq == seq && n == 1 && *b == seq; }));
    stalled.release(pool); // Administrative withdrawal, no publication.
    assert(stalled.empty() && other.empty() && !pool.borrowed());
    pool.close();
    pool.service();
    assert(!budget.charged());
}

int main() {
    handoff_bursts();
    wide_window();
    exhausted_notifications();
    refill_accounting();
    byte_oracle();
    bitmap_queries();
    budget_and_retirement();
    grow_and_wrap();
    storage_equivalence();
    mailbox_race();
    puts("TCP receive pool: funding, growth, wrap, exhaustion and retirement passed");
}
