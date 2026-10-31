#include <kernel/execution_account.hpp>
#include <cassert>
#include <thread>
#include <atomic>

int main() {
    kernel::account::Execution value;
    uint64_t total;
    assert(value.read(10, total) && total == 0);
    value.begin(10);
    assert(value.read(20, total) && total == 10);
    value.end(30);
    assert(value.read(90, total) && total == 20);
    value.begin(100);
    assert(value.read(99, total) && total == 20);
    value.end(120);
    assert(value.read(130, total) && total == 40);
    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (unsigned i = 0; i < 100000; ++i) {
            value.begin(200 + 2 * i);
            value.end(201 + 2 * i);
        }
        done = true;
    });
    while (!done) {
        // No torn publication or unbounded reader retry under sustained writes.
        if (value.read(0, total))
            assert(total >= 40 && total <= 100040);
    }
    writer.join();
    assert(value.read(300000, total) && total == 100040);
}
