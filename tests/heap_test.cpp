// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/heap.hpp>
#include <kernel/virtual_memory.hpp>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace {
std::unordered_map<void*, size_t> backing;
bool fail_allocation;
size_t page_budget = SIZE_MAX;
}

// Provide synthetic page backing while linking the production heap. These
// hooks track reclaimed extents and inject deterministic allocation failures.
namespace kernel::memory {
PageAllocation allocate_pages(size_t count, bool guard) {
    assert(!guard);
    size_t used = 0;
    for (const auto& entry : backing)
        used += entry.second;
    if (fail_allocation || count > allocation_pages || count > page_budget - used)
        return {};
    void* data = std::aligned_alloc(page_size, count * page_size);
    if (!data)
        return {};
    std::memset(data, 0, count * page_size);
    backing[data] = count;
    return {data, count, false};
}

bool free_pages(PageAllocation allocation) {
    const auto found = backing.find(allocation.base);
    assert(found != backing.end() && found->second == allocation.count);
    std::free(allocation.base);
    backing.erase(found);
    return true;
}
}

// Exercise alignment, interior/double-free rejection, randomized ownership,
// zeroed storage, and OOM recovery without requiring a guest boot.
int main() {
    using namespace kernel::memory;
    assert(!allocate(0) && !allocate(SIZE_MAX) && !allocate(1, 0) && !allocate(1, 3));
    assert(!allocate(1, 8192) && !allocate_zeroed(SIZE_MAX, 2));
    assert(deallocate(nullptr) && !deallocate(reinterpret_cast<void*>(1)));
    fail_allocation = true;
    assert(!allocate(16) && !allocate(5000));
    fail_allocation = false;

    struct Object {
        uint8_t* pointer;
        size_t bytes;
        uint8_t value;
    };

    std::vector<Object> live;
    uint32_t rng = 0xabcdef;
    const auto random = [&]() {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return rng;
    };
    const auto check = [](const Object& object) {
        for (size_t i = 0; i < object.bytes; ++i)
            assert(object.pointer[i] == object.value);
    };
    for (size_t i = 0; i < 5000; ++i) {
        if (!live.empty() && random() % 3 == 0) {
            const auto index = random() % live.size();
            const auto object = live[index];
            check(object);
            assert(!deallocate(object.pointer + 1));
            assert(deallocate(object.pointer));
            assert(!deallocate(object.pointer));
            live[index] = live.back();
            live.pop_back();
        } else {
            const size_t bytes = 1 + random() % 9000;
            const size_t alignment = 1ull << (random() % 13);
            auto* pointer = static_cast<uint8_t*>(allocate(bytes, alignment));
            assert(pointer && reinterpret_cast<uintptr_t>(pointer) % alignment == 0);
            const auto value = static_cast<uint8_t>(random());
            std::memset(pointer, value, bytes);
            live.push_back({pointer, bytes, value});
        }
    }
    for (const auto& object : live) {
        check(object);
        assert(deallocate(object.pointer));
    }
    for (size_t alignment = 1; alignment <= 4096; alignment *= 2) {
        auto* pointer = static_cast<uint8_t*>(allocate_zeroed(3, 1100, alignment));
        assert(pointer && reinterpret_cast<uintptr_t>(pointer) % alignment == 0);
        for (size_t i = 0; i < 3300; ++i)
            assert(pointer[i] == 0);
        assert(deallocate(pointer));
    }
    // Keep a slab live, free one dirty slot, and verify zeroed reuse.
    auto* first = static_cast<uint8_t*>(allocate(16));
    auto* second = allocate(16);
    std::memset(first, 0xff, 16);
    assert(deallocate(first));
    auto* zero = static_cast<uint8_t*>(allocate_zeroed(1, 16));
    for (size_t i = 0; i < 16; ++i)
        assert(zero[i] == 0);
    assert(deallocate(second) && deallocate(zero));
    assert(!backing.empty()); // Bounded warm slabs deliberately retain backing.
    trim_heap();
    assert(backing.empty());
    auto* warm = allocate(96);
    assert(warm && deallocate(warm));
    fail_allocation = true;
    for (unsigned i = 0; i < 1000; ++i) {
        auto* p = allocate(96);
        assert(p && deallocate(p));
    }
    fail_allocation = false;
    // Retained slabs are bounded and explicit trim returns all their backing.
    assert(backing.size() == 1);
    page_budget = 2;
    auto* pressure = allocate(5000); // Must trim the warm slab before retrying.
    assert(pressure && backing.size() == 1 && deallocate(pressure));
    assert(backing.empty());
    page_budget = SIZE_MAX;
    warm = allocate(96);
    assert(warm && deallocate(warm));
    assert(trim_heap() == 1 && backing.empty());
    std::puts(
        "PASS: heap alignment, randomized allocation/free, zeroing, OOM and backing reclamation");
}
