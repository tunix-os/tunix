#include "../userspace/libc/service_dispatch.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace tunix::dispatch;

namespace {
struct Control {
    bool open;
} old{true}, fresh{true};

Control* offered = &old;
unsigned probes[2], calls[2];
bool eligible = true, reenter = false;
Result reply = Result::completed(3);
Dispatcher<2>* current;
extern const Adapter* const adapters[2];

void* first(unsigned fd) {
    ++probes[0];
    if (reenter) {
        reenter = false;
        // A simulated signal interrupts enrollment before the cache publishes
        // its control pointer. It cannot recursively enroll or deadlock.
        assert(current->invoke(adapters, fd, nullptr, nullptr, 8, false).fallback());
    }
    return eligible && fd != 17 ? offered : nullptr;
}

void* second(unsigned fd) {
    ++probes[1];
    return fd == 17 ? &fresh : nullptr;
}

bool live(void* p) {
    return static_cast<Control*>(p)->open;
}

Result read(void*, void*, size_t) {
    ++calls[0];
    return reply;
}

Result write(void*, const void*, size_t) {
    ++calls[1];
    return reply;
}

const Adapter a{first, live, read, write}, b{second, live, read, write};
const Adapter* const adapters[]{&a, &b};
}

int main() {
    Dispatcher<2> cache;
    current = &cache;
    for (int fd : {-1, TU_OPEN_MAX})
        assert(cache.invoke(adapters, fd, nullptr, nullptr, 8, false).fallback());
    assert(cache.invoke(adapters, 4, nullptr, nullptr, 0, false).fallback());
    assert(cache.invoke(adapters, 4, nullptr, nullptr, SIZE_MAX, false).fallback());
    assert(!probes[0] && !probes[1]);

    eligible = false;
    for (unsigned i = 0; i < 32; ++i)
        assert(cache.invoke(adapters, 4, nullptr, nullptr, 8, false).fallback());
    assert(probes[0] == 1 && probes[1] == 1);
    eligible = true;
    assert(cache.invoke(adapters, 4, nullptr, nullptr, 8, false).fallback());
    cache.reset(4);
    reenter = true;
    assert(cache.invoke(adapters, 4, nullptr, nullptr, 8, false).value == 3);
    assert(probes[0] == 2 && probes[1] == 2 && calls[0] == 1);
    for (unsigned i = 0; i < 32; ++i)
        assert(cache.invoke(adapters, 4, nullptr, nullptr, 8, true).value == 3);
    assert(probes[0] == 2 && calls[1] == 32);

    // Closed inherited/retired mappings force fresh enrollment, independent of
    // libc hooks. No positive cache retargets because an FD number was reused.
    old.open = false;
    offered = &fresh;
    assert(cache.invoke(adapters, 4, nullptr, nullptr, 8, false).value == 3);
    assert(probes[0] == 3);
    const auto other_probes = probes[1];
    for (auto state : {State::not_submitted, State::rejected_without_effects}) {
        reply = {state, 0};
        assert(cache.invoke(adapters, 4, nullptr, nullptr, 8, true).fallback());
    }
    for (auto result :
         {Result::unknown(), Result{State::unknown, 8}, Result::completed(9),
          Result::completed(-4096), Result{State::not_submitted, 1}, Result{State(99), 0}}) {
        reply = result;
        const auto actual = cache.invoke(adapters, 4, nullptr, nullptr, 8, true);
        assert(!actual.fallback() && actual.state == State::unknown && actual.value == -TU_EIO);
    }
    // Neither a backend decline nor unknown completion probes another adapter.
    assert(probes[1] == other_probes);
    for (long value : {0L, 8L, -long(TU_EFAULT), -long(TU_EINTR)}) {
        reply = Result::completed(value);
        const auto actual = cache.invoke(adapters, 4, nullptr, nullptr, 8, false);
        assert(actual.state == State::completed && actual.value == value);
    }
    reply = Result::completed(5);
    assert(cache.invoke(adapters, 17, nullptr, nullptr, 8, false).value == 5);
    const auto second_before = probes[1];
    assert(cache.invoke(adapters, 17, nullptr, nullptr, 8, true).value == 5);
    assert(probes[1] == second_before);
    fresh.open = false;
    eligible = false;
    assert(cache.invoke(adapters, 4, nullptr, nullptr, 8, false).fallback());
    const auto before = probes[0];
    cache.reset(-1);
    assert(cache.invoke(adapters, 4, nullptr, nullptr, 8, false).fallback());
    assert(probes[0] == before + 1);
    puts("service-dispatch: cache, reentry, stale bindings and no-replay result routing passed");
}
