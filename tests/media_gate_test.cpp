#include <kernel/block.hpp>
#include <atomic>
#include <cassert>
#include <thread>
#include <vector>
#include <cstdio>
using kernel::block::MediaGate;

int main() {
    MediaGate gate;
    assert(!gate.release_read() && !gate.end_mutation());
    assert(gate.acquire_read() && gate.acquire_read() && !gate.begin_mutation());
    assert(gate.release_read() && !gate.begin_mutation());
    assert(gate.release_read() && gate.begin_mutation() && gate.begin_mutation());
    assert(!gate.acquire_read() && gate.end_mutation() && !gate.acquire_read());
    assert(gate.end_mutation() && gate.acquire_read() && gate.release_read());

    std::atomic<unsigned> readers{0}, writers{0}, admitted_reads{0}, admitted_writes{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    for (unsigned n = 0; n < 8; ++n)
        workers.emplace_back([&, n] {
            while (!start.load())
                std::this_thread::yield();
            for (unsigned i = 0; i < 20000; ++i) {
                if (n & 1) {
                    if (!gate.acquire_read())
                        continue;
                    ++readers;
                    assert(!writers.load());
                    ++admitted_reads;
                    --readers;
                    assert(gate.release_read());
                } else {
                    if (!gate.begin_mutation())
                        continue;
                    ++writers;
                    assert(!readers.load());
                    ++admitted_writes;
                    --writers;
                    assert(gate.end_mutation());
                }
            }
        });
    start = true;
    for (auto& worker : workers)
        worker.join();
    assert(admitted_reads && admitted_writes);
    assert(gate.acquire_read() && gate.release_read());
    assert(gate.begin_mutation() && gate.end_mutation());
    puts("PASS: concurrent media reader/mutation exclusion and balanced lifecycle");
}
