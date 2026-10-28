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

    uint64_t epoch = 0, next = 0;
    assert(gate.begin_read_io() && !gate.acquire_write(epoch) && !epoch);
    assert(gate.end_read_io() && !gate.end_read_io());
    assert(gate.acquire_write(epoch) && epoch);
    assert(!gate.acquire_read() && !gate.begin_read_io() && !gate.begin_mutation());
    assert(!gate.acquire_write(next) && !next);
    assert(gate.begin_owned(epoch) && !gate.release_write(epoch));
    assert(!gate.end_owned(epoch + 1) && !gate.release_read() && !gate.end_mutation());
    assert(gate.end_owned(epoch) && !gate.end_owned(epoch) && gate.release_write(epoch));
    assert(gate.acquire_write(next) && next != epoch && !gate.begin_owned(epoch));
    assert(!gate.release_write(epoch) && gate.release_write(next));

    std::atomic<unsigned> readers{0}, writers{0}, admitted_reads{0}, admitted_writes{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    for (unsigned n = 0; n < 8; ++n)
        workers.emplace_back([&, n] {
            while (!start.load())
                std::this_thread::yield();
            for (unsigned i = 0; i < 20000; ++i) {
                if (n == 7) {
                    uint64_t owner;
                    if (!gate.acquire_write(owner))
                        continue;
                    assert(!writers.load() && !readers.load());
                    assert(gate.begin_owned(owner) && !gate.release_write(owner));
                    assert(gate.end_owned(owner) && gate.release_write(owner));
                } else if (n & 1) {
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
