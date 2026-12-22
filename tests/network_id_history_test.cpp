// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/internet/id_history.hpp"
#include <assert.h>
#include <stdio.h>
using namespace network::internet;

int main() {
    IdHistory history;
    uint16_t id = 999;
    assert(!history.admit(1, 1));
    assert(!history.recovery_fenced(0));
    assert(!history.initialize(0, 3));
    assert(history.initialize(1, 2));
    assert(!history.initialize(0, 1));
    assert(history.reserve_available(2));
    auto* first = history.admit(1, 0x0a000001);
    assert(first && !history.acquire(*first, UINT64_MAX, id) && id == 999);
    assert(history.recovery_fenced(10));
    assert(history.retry_deadline(1, 0x0a000001, 10) == 10 + DatagramIds::lifetime);
    assert(!history.recovery_fenced(0));
    assert(!history.acquire(*first, 9, id));
    assert(!history.acquire(*first, 10 + DatagramIds::lifetime - 1, id));
    const auto ready = 10 + DatagramIds::lifetime;
    assert(!history.needs_quiescence());
    assert(history.acquire(*first, ready, id) && id == 1);
    assert(history.needs_quiescence());
    history.quiescent(ready);
    assert(!history.needs_quiescence());
    // Interface removal/reconstruction does not reset source allocation history.
    assert(history.admit(1, 0x0a000001) == first);
    assert(history.acquire(*first, ready, id) && id == 3);
    assert(history.needs_quiescence());
    auto* other_domain = history.admit(2, 0x0a000001);
    assert(other_domain && other_domain != first);
    assert(!history.admit(1, 0x0a000002));
    assert(history.reserve_available(130));
    for (unsigned i = 2; i <= 131; ++i)
        assert(history.admit(1, 0x0a000000 + i));
    assert(history.find(1, 0x0a000001) == first);
    DatagramIds foreign;
    assert(!history.acquire(foreign, ready, id));
    for (unsigned n = 2; n < 32768; ++n)
        assert(history.acquire(*first, ready, id) && id == 1 + 2 * n);
    assert(!history.acquire(*first, UINT64_MAX, id));
    first->quiescent(ready);
    assert(history.retry_deadline(1, 0x0a000001, ready) == ready + DatagramIds::lifetime);
    assert(!history.acquire(*first, ready + DatagramIds::lifetime - 1, id));
    assert(history.acquire(*first, ready + DatagramIds::lifetime, id) && id == 1);
    // A fresh provider cannot infer retirement from the absence of history.
    IdHistory restarted;
    assert(restarted.initialize(1, 2) && restarted.reserve_available(1));
    auto* restored = restarted.admit(1, 0x0a000001);
    assert(restored && !restarted.acquire(*restored, UINT64_MAX, id));
    IdHistory isolated;
    assert(isolated.initialize(0, 1, 0) && isolated.reserve_available(1));
    auto* record = isolated.admit(1, 0x0a000001);
    assert(record && !isolated.acquire(*record, 100, id));
    assert(isolated.recovery_fenced(100) && isolated.acquire(*record, 100, id));
    auto absent = [](uint64_t, uint32_t) { return false; };
    isolated.reclaim(100 + DatagramIds::lifetime, absent);
    assert(!isolated.available()); // Elapsed time alone cannot replace a TX fence.
    isolated.quiescent(200);
    isolated.reclaim(200 + DatagramIds::lifetime - 1, absent);
    assert(!isolated.available());
    isolated.reclaim(200 + DatagramIds::lifetime, [](uint64_t, uint32_t) { return true; });
    assert(!isolated.available()); // Still published.
    isolated.reclaim(200 + DatagramIds::lifetime, absent);
    assert(isolated.available() == 1 && isolated.admit(1, 0x0a000002));
    puts("network ID history: source retention, recovery fence, exhaustion and bounds passed");
}
