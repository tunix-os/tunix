// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/clock_references.hpp>
#include <cassert>

int main() {
    kernel::account::ClockReferences refs;
    tunix_clock_target target{5, 0, 1, 0};
    const auto first = refs.insert(target);
    assert(first >= 16 && refs.insert(target) == first);
    assert(refs.get(first) && !refs.get(2));
    uint64_t sample = 100;
    assert(refs.observe(first, sample) && sample == 100);
    sample = 99;
    assert(refs.observe(first, sample) && sample == 100);
    assert(!refs.observe(first + 1, sample));
    kernel::account::ClockReferences child;
    assert(child.clone(refs));
    assert(child.find(target) == first && child.next == refs.next);
    refs.erase(first); // Reclaimed dead target, not a reusable token.
    target.process_generation = 2;
    const auto second = refs.insert(target);
    assert(second != first && !refs.get(first));
    assert(child.find({5, 0, 1, 0}) == first);
    for (unsigned i = 1; i <= 4096; ++i)
        assert(refs.insert({int32_t(i + 10), 0, 1, 0}));
    assert(refs.count() == 4097 && refs.find({4106, 0, 1, 0}));
    const auto previous_next = refs.next;
    refs.sweep([](const tunix_clock_target& t) { return t.pid > 10; });
    assert(refs.count() == 1 && refs.get(second) && refs.next == previous_next);
    assert(child.get(first) && child.get(first)->observed_ns == 100);
    refs.erase(second);
    refs.next = INT32_MAX;
    assert(refs.insert({99, 99, 1, 2}) == INT32_MAX);
    refs.erase(INT32_MAX);
    assert(!refs.insert({99, 99, 1, 3}) && refs.next == uint32_t(INT32_MAX) + 1);
}
