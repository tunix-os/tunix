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
    auto child = refs;
    assert(child.find(target) == first && child.next == refs.next);
    *refs.get(first) = {}; // Reclaimed dead target, not a reusable token.
    target.process_generation = 2;
    const auto second = refs.insert(target);
    assert(second != first && !refs.get(first));
    assert(child.find({5, 0, 1, 0}) == first);
    for (unsigned i = 1; i < refs.capacity; ++i)
        assert(refs.insert({int32_t(i + 10), 0, 1, 0}));
    const auto next = refs.next;
    assert(!refs.insert({9999, 0, 1, 0}) && refs.next == next);
    *refs.get(second) = {};
    refs.next = INT32_MAX;
    assert(refs.insert({99, 99, 1, 2}) == INT32_MAX);
    *refs.get(INT32_MAX) = {};
    assert(!refs.insert({99, 99, 1, 3}) && refs.next == uint32_t(INT32_MAX) + 1);
}
