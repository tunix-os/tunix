#include "userspace/services/network/tcp/directory.hpp"
#include <assert.h>
#include <atomic>
#include <stdio.h>
#include <thread>
#include <vector>

using namespace network::tcp;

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
            while (!start.load()) std::this_thread::yield();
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
            while (!start.load()) std::this_thread::yield();
            for (unsigned round = 0; round < 10000; ++round) {
                Binding found;
                assert(directory.lookup(tuple, found));
                if (!found.listener) {
                    assert(found.tuple == tuple && found.endpoint >= 100);
                    assert((found.endpoint - 100) % 8 == i);
                } else assert(found.endpoint == listener.endpoint);
            }
        });
    }
    start = true;
    for (auto& worker : workers) worker.join();

    // Accepted publications remain reachable after the listener disappears.
    Binding child{200000, {0x7f000001, 0x7f000002, 18080, 21000}, 0, false, true};
    assert(!directory.child(listener.endpoint, child));
    directory.release(listener);
    Binding found;
    assert(directory.lookup(child.tuple, found) && found.endpoint == child.endpoint);
    directory.release(child);
    assert(!directory.lookup(child.tuple, found));
    assert(directory.child(listener.endpoint, child) == EBADF);

    // One port shard has room while a particular tuple shard may fill. Every
    // refusal must leave the listener/bind view unchanged and releasable.
    Directory<16, 2, 2> bounded(7);
    Binding listeners[16], children[16];
    unsigned failures = 0;
    for (unsigned i = 0; i < 16; ++i) {
        listeners[i] = {i + 1, {0x7f000001, 0, uint16_t(20000 + i), 0}, 0, false, true};
        assert(!bounded.bind(listeners[i], false));
        listeners[i].listener = true;
        assert(!bounded.update(listeners[i]));
        for (unsigned peer = 1; peer < 512; ++peer) {
            children[i] = {i + 100, {0x7f000001, peer, uint16_t(20000 + i), 30000}, 0, false, true};
            const int result = bounded.child(listeners[i].endpoint, children[i]);
            if (result == ENOBUFS) {
                ++failures;
                assert(bounded.lookup(children[i].tuple, found) && found.endpoint == listeners[i].endpoint);
                continue;
            }
            assert(!result);
            if (peer == 511) break;
            bounded.release(children[i]);
        }
    }
    assert(failures); // Fixed independent input set exercises tuple-shard exhaustion.
    for (unsigned i = 0; i < 16; ++i) {
        bounded.release(children[i]);
        bounded.release(listeners[i]);
    }
    // One hot listener must grow beyond the old 63-child port-shard ceiling.
    // Independent owners publish concurrently; exact tuple lookup stays sharded.
    Directory<16, 8, 1024> growing(99);
    Binding hot{1, {0x7f000001, 0, 19000, 0}, 0, false, true};
    assert(!growing.bind(hot, false));
    hot.listener = true;
    assert(!growing.update(hot));
    std::vector<Binding> many(512);
    workers.clear();
    for (unsigned owner = 0; owner < 8; ++owner)
        workers.emplace_back([&, owner] {
            for (unsigned i = owner; i < many.size(); i += 8) {
                many[i] = {i + 2, {0x7f000001, 0x7f000002, 19000, uint16_t(20000 + i)}, owner, false, true};
                int result = ENOBUFS;
                for (unsigned attempt = 0; attempt < 4096 && result == ENOBUFS; ++attempt) {
                    result = growing.child(hot.endpoint, many[i]);
                    if (result == ENOBUFS) std::this_thread::yield();
                }
                assert(!result);
            }
        });
    for (auto& worker : workers) worker.join();
    growing.release(hot);
    for (auto& value : many) {
        assert(growing.lookup(value.tuple, found) && found.endpoint == value.endpoint);
        growing.release(value);
        assert(!growing.lookup(value.tuple, found));
    }
    puts("network TCP directory: sharded lookup, concurrent retirement and admission rollback passed");
}
