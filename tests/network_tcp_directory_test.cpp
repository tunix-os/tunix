// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/tcp/directory.hpp"
#include <assert.h>
#include <atomic>
#include <stdio.h>
#include <thread>
#include <vector>

using namespace network::tcp;

struct CollidingFamily : network::IPv4Family {
    static uint64_t hash(Address, Address) {
        return 0;
    }
};

int main() {
    Directory<> directory(0x3b290a4cc5d81e07ull);
    Binding listener{1, {0x7f000001, 0, 18080, 0}, 0, false, true};
    assert(!directory.bind(listener, false));
    listener.listener = true;
    assert(!directory.update(listener));
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < 8; ++i) {
        workers.emplace_back([&, i] {
            const Tuple tuple{0x7f000001, 0x7f000002 + i, 18080, uint16_t(20000 + i)};
            while (!start.load())
                std::this_thread::yield();
            for (unsigned round = 0; round < 2000; ++round) {
                Binding child{100 + round * 8 + i, tuple, 0, false, true};
                assert(!directory.child(listener.endpoint, child));
                Binding found;
                assert(directory.lookup(tuple, found) && found.endpoint == child.endpoint);
                auto duplicate = child;
                duplicate.endpoint += 100000;
                assert(directory.child(listener.endpoint, duplicate) == EADDRINUSE);
                auto retarget = child;
                ++retarget.tuple.peer_port;
                assert(directory.update(retarget) == EINVAL);
                assert(directory.lookup(tuple, found) && found.endpoint == child.endpoint);
                directory.release(child);
                assert(directory.lookup(tuple, found) && found.endpoint == listener.endpoint);
            }
        });
        workers.emplace_back([&, i] {
            const Tuple tuple{0x7f000001, 0x7f000002 + i, 18080, uint16_t(20000 + i)};
            while (!start.load())
                std::this_thread::yield();
            for (unsigned round = 0; round < 10000; ++round) {
                Binding found;
                assert(directory.lookup(tuple, found));
                if (!found.listener) {
                    assert(found.tuple == tuple && found.endpoint >= 100);
                    assert((found.endpoint - 100) % 8 == i);
                } else
                    assert(found.endpoint == listener.endpoint);
            }
        });
    }
    start = true;
    for (auto& worker : workers)
        worker.join();

    // Accepted publications remain reachable after the listener disappears.
    Binding child{200000, {0x7f000001, 0x7f000002, 18080, 21000}, 0, false, true};
    assert(!directory.child(listener.endpoint, child));
    directory.release(listener);
    Binding found;
    assert(directory.lookup(child.tuple, found) && found.endpoint == child.endpoint);
    directory.release(child);
    assert(!directory.lookup(child.tuple, found));
    assert(directory.child(listener.endpoint, child) == EBADF);

    // Concentrate all records in one port and one tuple shard. Admission
    // must pass the former 1,024-record cutoffs in both indexes.
    Directory<1> growing(99);
    Binding hot{1, {0x7f000001, 0, 19000, 0}, 0, false, true};
    assert(!growing.bind(hot, false));
    hot.listener = true;
    assert(!growing.update(hot));
    std::vector<Binding> many(4096);
    workers.clear();
    for (unsigned owner = 0; owner < 8; ++owner)
        workers.emplace_back([&, owner] {
            for (unsigned i = owner; i < many.size(); i += 8) {
                many[i] = {i + 2,
                           {0x7f000001, 0x7f000002, 19000, uint16_t(20000 + i)},
                           owner,
                           false,
                           true};
                assert(!growing.child(hot.endpoint, many[i]));
            }
        });
    for (auto& worker : workers)
        worker.join();
    growing.release(hot);
    for (auto& value : many) {
        assert(growing.lookup(value.tuple, found) && found.endpoint == value.endpoint);
        growing.release(value);
        assert(!growing.lookup(value.tuple, found));
    }
    // Port hashes match while peer addresses differ. Lookup, duplicate
    // refusal and retirement must all compare the full tuple.
    Directory<1, CollidingFamily> collisions(19);
    BasicBinding<CollidingFamily> wildcard{1, {0, 0, 18080, 0}, 0, false, true};
    assert(!collisions.bind(wildcard, false));
    wildcard.listener = true;
    assert(!collisions.update(wildcard));
    BasicBinding<CollidingFamily> a{2, {1, 2, 18080, 31000}, 0, false, true};
    auto b = a;
    b.endpoint = 3;
    b.tuple.peer = 3;
    assert(!collisions.child(1, a) && !collisions.child(1, b));
    auto duplicate = b;
    duplicate.endpoint = 4;
    assert(collisions.child(1, duplicate) == EADDRINUSE);
    collisions.release(a);
    BasicBinding<CollidingFamily> selected;
    assert(collisions.lookup(a.tuple, selected) && selected.endpoint == 1);
    assert(collisions.lookup(b.tuple, selected) && selected.endpoint == 3);
    collisions.release(b);
    collisions.release(wildcard);
    puts(
        "network TCP directory: 4,096 live tuples in one shard, concurrent lookup and retirement passed");
}
