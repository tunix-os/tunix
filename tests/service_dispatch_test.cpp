// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/libc/service_dispatch.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace tunix::dispatch;

namespace {
struct alignas(8) Control {
    bool open;
} old{true}, fresh{true};

Control* offered = &old;
unsigned probes, calls[2], activations;
bool eligible = true, reenter = false;
Result reply = Result::completed(3);
extern const Adapter* const adapters[2];
Offer probe(unsigned fd);
using Cache = Dispatcher<adapters, probe>;
Cache* current;

Offer probe(unsigned fd) {
    ++probes;
    if (reenter) {
        reenter = false;
        // A signal handler interrupting enrollment cannot recursively enroll.
        assert(current->invoke(fd, nullptr, nullptr, 8, false).fallback());
    }
    if (fd == 17)
        return {31, &fresh};
    if (fd == 18)
        return {1234, &fresh}; // Unknown interface from a newer kernel.
    return eligible ? Offer{3, offered} : Offer{};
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

const Adapter a{3, nullptr, live, read, write};
const Adapter b{31, [](void*) { ++activations; }, live, read, write};
const Adapter* const adapters[]{&a, &b};
}

int main() {
    Cache cache;
    current = &cache;
    assert(cache.invoke(-1, nullptr, nullptr, 8, false).fallback());
    assert(cache.invoke(4, nullptr, nullptr, 0, false).fallback());
    assert(cache.invoke(4, nullptr, nullptr, SIZE_MAX, false).fallback());
    assert(!probes);

    eligible = false;
    for (unsigned i = 0; i < 32; ++i)
        assert(cache.invoke(4, nullptr, nullptr, 8, false).fallback());
    assert(probes == 1);
    eligible = true;
    assert(cache.invoke(4, nullptr, nullptr, 8, false).fallback());
    cache.reset(4);
    reenter = true;
    assert(cache.invoke(4, nullptr, nullptr, 8, false).value == 3);
    assert(probes == 2 && calls[0] == 1);
    for (unsigned i = 0; i < 32; ++i)
        assert(cache.invoke(4, nullptr, nullptr, 8, true).value == 3);
    assert(probes == 2 && calls[1] == 32);

    // Closed inherited/retired mappings force fresh enrollment, independent of
    // libc hooks. No positive cache retargets because an FD number was reused.
    old.open = false;
    offered = &fresh;
    assert(cache.invoke(4, nullptr, nullptr, 8, false).value == 3);
    assert(probes == 3);
    const auto other_probes = probes;
    for (auto state : {State::not_submitted, State::rejected_without_effects}) {
        reply = {state, 0};
        assert(cache.invoke(4, nullptr, nullptr, 8, true).fallback());
    }
    for (auto result :
         {Result::unknown(), Result{State::unknown, 8}, Result::completed(9),
          Result::completed(-4096), Result{State::not_submitted, 1}, Result{State(99), 0}}) {
        reply = result;
        const auto actual = cache.invoke(4, nullptr, nullptr, 8, true);
        assert(!actual.fallback() && actual.state == State::unknown && actual.value == -TU_EIO);
    }
    // Neither a backend decline nor unknown completion probes another adapter.
    assert(probes == other_probes);
    for (long value : {0L, 8L, -long(TU_EFAULT), -long(TU_EINTR)}) {
        reply = Result::completed(value);
        const auto actual = cache.invoke(4, nullptr, nullptr, 8, false);
        assert(actual.state == State::completed && actual.value == value);
    }
    reply = Result::completed(5);
    assert(cache.invoke(17, nullptr, nullptr, 8, false).value == 5);
    const auto second_before = probes;
    assert(cache.invoke(17, nullptr, nullptr, 8, true).value == 5);
    assert(probes == second_before && activations == 1);
    assert(cache.cached(17).adapter == &b && cache.cached(4).adapter == &a);
    assert(!cache.cached(18).control && probes == second_before);
    assert(cache.invoke(18, nullptr, nullptr, 8, true).fallback());
    assert(!cache.binding(18).control && probes == second_before + 1);
    fresh.open = false;
    eligible = false;
    assert(cache.invoke(4, nullptr, nullptr, 8, false).fallback());
    const auto before = probes;
    cache.reset(-1);
    assert(cache.invoke(4, nullptr, nullptr, 8, false).fallback());
    assert(probes == before + 1);
    constexpr int high = 200000;
    constexpr int collision = high + 4096;
    const auto start = probes;
    assert(!cache.cached(high).control && !cache.cached(collision).control);
    fresh.open = true;
    reenter = true;
    assert(!cache.binding(high).control); // Reentrant probe falls back.
    eligible = true;
    assert(!cache.binding(high).control && probes == start + 1);
    cache.reset(high);
    assert(cache.binding(high).control == &fresh && probes == start + 2);
    old.open = true;
    offered = &old;
    assert(cache.binding(collision).control == &old && probes == start + 3);
    assert(cache.binding(high).control == &old && probes == start + 4);
    assert(cache.cached(high).control == &old && !cache.cached(collision).control);
    puts("service-dispatch: cache, reentry, stale bindings and no-replay result routing passed");
}
