// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/user_regions.hpp>
#include <kernel/user_pmd.hpp>
#include <cassert>
#include <cstdio>
#include <algorithm>
#include <map>
#include <random>
#include <vector>

using namespace kernel::user;

namespace {
struct Summary {
    unsigned height = 0;
    size_t count = 0, gap = 0;
    uintptr_t first = 0, last = 0;
    size_t pmd_gap = 0;
};

// Use wider test arithmetic to model an address just beyond UINTPTR_MAX.
using Address = unsigned __int128;

Address next_address(uintptr_t input, size_t alignment) {
    return (Address(input) + alignment - 1) / alignment * alignment;
}

size_t pmd_room(uintptr_t begin, uintptr_t end) {
    const auto cursor = next_address(begin, pmd::bytes);
    return cursor < end ? size_t(end - cursor) : 0;
}

Summary validate(const Region* node) {
    if (!node) {
        return {};
    }
    const auto left = validate(node->left), right = validate(node->right);
    assert(node->begin < node->end);
    assert(!left.count || left.last <= node->begin);
    assert(!right.count || node->end <= right.first);
    assert(int(left.height) - int(right.height) <= 1);
    assert(int(right.height) - int(left.height) <= 1);
    Summary result{1 + std::max(left.height, right.height), 1 + left.count + right.count,
                   std::max(left.gap, right.gap),           left.count ? left.first : node->begin,
                   right.count ? right.last : node->end,    std::max(left.pmd_gap, right.pmd_gap)};
    if (left.count) {
        result.gap = std::max(result.gap, node->begin - left.last);
        result.pmd_gap = std::max(result.pmd_gap, pmd_room(left.last, node->begin));
    }
    if (right.count) {
        result.gap = std::max(result.gap, right.first - node->end);
        result.pmd_gap = std::max(result.pmd_gap, pmd_room(node->end, right.first));
    }
    assert(node->height == result.height && node->first == result.first &&
           node->last == result.last && node->gap == result.gap && node->pmd_gap == result.pmd_gap);
    return result;
}

uintptr_t oracle_gap(const std::map<uintptr_t, Region*>& regions, uintptr_t begin, uintptr_t end,
                     size_t bytes, size_t alignment = 1) {
    if (!begin || begin >= end || !bytes || bytes > end - begin) {
        return 0;
    }
    auto cursor = next_address(begin, alignment);
    for (const auto& [address, node] : regions) {
        if (node->end <= cursor) {
            continue;
        }
        const auto boundary = std::min(end, address);
        if (cursor < boundary && bytes <= boundary - cursor) {
            return cursor;
        }
        cursor = next_address(node->end, alignment);
        if (cursor >= end) {
            return 0;
        }
    }
    return cursor + bytes <= end ? uintptr_t(cursor) : 0;
}

void randomized() {
    RegionIndex index;
    std::map<uintptr_t, Region*> oracle;
    std::vector<Region> nodes(2048);
    std::vector<bool> used(nodes.size());
    std::mt19937_64 rng(0x54554e4958);
    for (unsigned round = 0; round < 30000; ++round) {
        const auto slot = rng() % nodes.size();
        if (used[slot]) {
            assert(index.remove(nodes[slot].begin) == &nodes[slot]);
            oracle.erase(nodes[slot].begin);
            used[slot] = false;
        } else {
            const auto begin = 4096 * (1 + rng() % 4096);
            const auto end = begin + 4096 * (1 + rng() % 8);
            bool overlap = false;
            for (const auto& [address, node] : oracle) {
                overlap |= address < end && node->end > begin;
            }
            nodes[slot] = {begin, end};
            assert(index.insert(nodes[slot]) == !overlap);
            if (!overlap) {
                oracle[begin] = &nodes[slot];
                used[slot] = true;
            }
        }
        const auto begin = 4096 * (1 + rng() % 4096) + rng() % 4096;
        const auto end = begin + 4096 * (1 + rng() % 32);
        const auto bytes = 1 + rng() % (12 * 4096);
        assert(index.find_gap(begin, end, bytes) == oracle_gap(oracle, begin, end, bytes));
        const size_t alignment = size_t(1) << (rng() % 24);
        const auto stop = end + rng() % (4 * pmd::bytes);
        assert(index.find_aligned_gap(begin, stop, bytes, alignment) ==
               oracle_gap(oracle, begin, stop, bytes, alignment));
        assert(index.find_aligned_gap(begin, stop, bytes, pmd::bytes) ==
               oracle_gap(oracle, begin, stop, bytes, pmd::bytes));
        const auto bound = oracle.lower_bound(begin);
        assert(index.lower_bound(begin) == (bound == oracle.end() ? nullptr : bound->second));
        Region* found = nullptr;
        for (const auto& [address, node] : oracle) {
            if (address <= begin && begin < node->end) {
                found = node;
            }
        }
        assert(index.find(begin) == found);
        assert(index.covered(begin, end) == (oracle_gap(oracle, begin, end, 1) == 0));
        if (!(round % 128)) {
            assert(validate(index.root()).count == oracle.size());
        }
        assert(index.count() == oracle.size());
        size_t expected_bytes = 0;
        for (const auto& [address, region] : oracle)
            expected_bytes += region->end - address;
        assert(index.bytes() == expected_bytes);
    }
    for (const auto& [address, node] : oracle) {
        assert(index.remove(address) == node);
        validate(index.root());
    }
    assert(index.count() == 0 && !index.root() && !index.bytes());
}

void fragmented_pmd() {
    // Each 8 KiB blocker straddles two PMDs. Nearly 4 MiB of raw space
    // separates adjacent blockers, but neither PMD is completely free.
    constexpr auto page = 4096;
    constexpr auto start = pmd::bytes, stride = 2 * pmd::bytes;
    RegionIndex index;
    std::vector<Region> nodes(16384);
    const auto end = start + nodes.size() * stride;
    for (size_t i = 0; i < nodes.size(); ++i) {
        const auto boundary = start + i * stride + pmd::bytes;
        nodes[i] = {boundary - page, boundary + page};
        assert(index.insert(nodes[i]));
    }
    const auto full = validate(index.root());
    assert(full.gap == stride - 2 * page && full.pmd_gap == pmd::bytes - page);
    size_t visits = 0;
    assert(!index.find_aligned_gap(start, end, pmd::bytes, pmd::bytes, &visits));
    assert(visits == 1);
    assert(index.find_aligned_gap(start, end + pmd::bytes, pmd::bytes, pmd::bytes, &visits) == end);
    assert(visits == 1);
    const auto i = nodes.size() / 3;
    assert(index.remove(nodes[i].begin) == &nodes[i]);
    const auto gap = start + i * stride;
    assert(index.find_aligned_gap(start, end, stride, pmd::bytes, &visits) == gap);
    assert(visits <= 2 * full.height);
    assert(index.find_aligned_gap(gap + 1, end, pmd::bytes, pmd::bytes) == gap + pmd::bytes);
    assert(index.insert(nodes[i]));
    assert(!index.find_aligned_gap(start, end, pmd::bytes, pmd::bytes, &visits));
    assert(visits == 1);
    for (auto& node : nodes)
        assert(index.remove(node.begin) == &node);

    // Leave too little space after a blocker for the next aligned start.
    Region tail{UINTPTR_MAX - 31, UINTPTR_MAX - 4};
    assert(index.insert(tail));
    assert(!index.find_aligned_gap(tail.begin, UINTPTR_MAX, 1, 16));
    assert(!index.find_aligned_gap(start, end, pmd::bytes, 0, &visits) && !visits);
    std::puts("PASS: 16384 PMD alignment conflicts pruned at root, hole restored and retired");
}

void ordered_and_fragmented() {
    RegionIndex index;
    std::vector<Region> nodes(16384);
    for (size_t i = 0; i < nodes.size(); ++i) {
        nodes[i] = {0x10000 + i * 8192, 0x11000 + i * 8192};
        assert(index.insert(nodes[i]));
    }
    assert(validate(index.root()).count == nodes.size());
    assert(index.root()->height <= 21);
    size_t visited;
    const auto end = nodes.back().end;
    assert(index.find_gap(0x10000, end + 8192, 8192, &visited) == end);
    assert(visited == 1); // Augmentation skips all 16K undersized gaps.
    assert(!index.find_gap(0x10000, end, 8192, &visited) && visited == 1);
    assert(!index.find_gap(0x10000, end, SIZE_MAX));
    assert(!index.find_gap(0, end, 1));
    assert(!index.find_gap(0x10000, end, 0));
    Region overlap{nodes[17].begin - 1, nodes[17].end + 1};
    assert(!index.insert(overlap));
    assert(index.first_overlap(overlap.begin, overlap.end) == &nodes[17]);
    assert(!index.remove(123));
    for (size_t i = nodes.size(); i--;) {
        assert(index.remove(nodes[i].begin) == &nodes[i]);
        if (!(i % 128)) {
            validate(index.root());
        }
    }
    Region low{1, 5}, high{UINTPTR_MAX - 8, UINTPTR_MAX};
    assert(index.insert(low) && index.insert(high));
    assert(index.find_gap(1, UINTPTR_MAX, UINTPTR_MAX - 13) == 5);
    assert(!index.find_gap(1, UINTPTR_MAX, UINTPTR_MAX - 12));
    assert(index.find_aligned_gap(1, 0x1000, 8, 16) == 16);
    assert(!index.find_aligned_gap(1, 0x1000, 8, 12));
    assert(!index.find_aligned_gap(UINTPTR_MAX - 7, UINTPTR_MAX, 1, 16));
    assert(index.find(UINTPTR_MAX - 1) == &high && !index.find(UINTPTR_MAX));
    std::puts("PASS: 16384 sorted regions, bounded AVL height, fragmented gap search visits=1");
}
}

int main() {
    randomized();
    ordered_and_fragmented();
    fragmented_pmd();
    std::puts("PASS: user region ordering, gap oracle, overlap, coverage, deletion and overflow");
}
