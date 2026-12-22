// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/directional_event.hpp"
#include <cassert>
#include <cstdio>

namespace {
using namespace tunix::service;
static_assert(sizeof(DirectionalState) == 128 && alignof(DirectionalState) == 64);
static_assert(__builtin_offsetof(DirectionalState, armed) == 64);
DirectionalState a{}, b{};
DirectionalEvent left, right;
unsigned calls{};
bool fail{}, rearm{};
int matched = 1;
}

extern "C" int futex(uint32_t* address, int operation, uint32_t count, const timespec*) {
    assert(address == reinterpret_cast<uint32_t*>(&a.sequence));
    assert(operation == TU_FUTEX_WAKE && count == INT32_MAX);
    ++calls;
    if (fail) {
        fail = false;
        errno = EINTR;
        return -1;
    }
    if (rearm) {
        rearm = false;
        right.disarm();
        assert(!right.arm());
    }
    return matched;
}

int main() {
    left.bind(&a, &b);
    right.bind(&b, &a);
    right.capture();
    assert(!left.publish() && !calls && a.sequence == 1);
    assert(right.predicate().expected == 0); // Capture precedes the queue scan.
    assert(!right.arm());
    assert(!left.publish() && calls == 1);
    assert(!left.publish() && calls == 1); // One wake per ticket, not per packet.
    right.disarm();
    right.capture();
    assert(right.predicate().expected == 3);
    assert(!right.arm());
    rearm = true;
    assert(!left.publish() && calls == 2); // Delayed publisher saw the old ticket.
    assert(!left.publish() && calls == 3); // The new park still needs a wake.
    right.disarm();
    assert(!right.arm());
    fail = true;
    assert(left.publish() == EINTR && calls == 4);
    assert(!left.publish() && calls == 5); // Failed wake must not suppress retry.
    right.disarm();
    for (unsigned i = 0; i < 10000; ++i)
        assert(!left.publish());
    assert(calls == 5 && left.wakes == 4 && left.publications == 10007);
    assert(!right.arm());
    matched = 0; // The peer armed, but its kernel subscription is still absent.
    assert(!left.publish() && calls == 6);
    matched = 1;
    assert(!left.publish() && calls == 7); // Last completion must wake this same ticket.
    assert(!left.publish() && calls == 7);
    right.disarm();
    for (auto value : a.reserved)
        assert(!value);
    for (auto value : b.reserved)
        assert(!value);
    assert(!a.armed && !b.armed && !b.sequence);
    puts("directional events: unarmed publication, ticket coalescing, stale wake and retry passed");
}
