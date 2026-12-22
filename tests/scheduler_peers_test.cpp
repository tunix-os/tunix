// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/scheduler_peers.hpp>
#include <cassert>
#include <cstdio>
#include <random>

using namespace kernel::sched;

int main() {
    static_assert(balance_event(UINT64_MAX, UINT64_MAX) == UINT64_MAX);
    static_assert(balance_event(100000, 120000) == 120000);
    static_assert(balance_event(100000, 160000) == 100000);
    static_assert(balance_event(100000, 90000) == 90000);
    std::mt19937_64 random(0x11c);
    for (unsigned trial = 0; trial < 10000; ++trial) {
        const unsigned self = random() % 64;
        const uint64_t online = random() | (1ull << self);
        const uint64_t llc = random() | (1ull << self);
        PeerCursor cursor{unsigned(random()), unsigned(random())};
        uint64_t seen = 0;
        for (unsigned attempt = 0; attempt < 64; ++attempt) {
            const auto selection = peers(self, online, llc, cursor);
            assert(selection.count <= 3);
            uint64_t unique = 0;
            unsigned near = 0, far = 0;
            for (size_t i = 0; i < selection.count; ++i) {
                const auto bit = 1ull << selection.cpus[i];
                assert((online & bit) && selection.cpus[i] != self && !(unique & bit));
                unique |= bit;
                if (llc & bit)
                    ++near;
                else
                    ++far;
            }
            assert(near <= 2 && far <= 1);
            seen |= unique;
        }
        assert(seen == (online & ~(1ull << self)));
    }
    PeerCursor cursor;
    assert(peers(63, 1ull << 63, UINT64_MAX, cursor).count == 0);
    assert(peers(64, UINT64_MAX, UINT64_MAX, cursor).count == 0);
    auto one = peers(63, (1ull << 63) | 1, 1ull << 63, cursor);
    assert(one.count == 1 && one.cpus[0] == 0);
    assert(!useful_move(0, 0) && !useful_move(1, 0) && useful_move(2, 0));
    assert(!useful_move(2, 1) && useful_move(3, 1) && !useful_move(0, UINT32_MAX));
    // Candidates are visited in a fixed cycle, while CPU choices also cycle.
    // A shared peer cursor can alias those periods and miss an affinity edge
    // forever. Candidate-owned cursors must each cover every destination.
    const uint64_t online_words[]{1, 3, 5};
    const uint64_t llc_words[]{0, 1, 5};
    bool reached[131]{};
    PeerCursor wide{129, 65};
    for (unsigned round = 0; round < 4; ++round) {
        const auto selection = peers(64, online_words, llc_words, 3, wide);
        assert(selection.count == 3 && selection.cpus[0] != selection.cpus[1]);
        for (unsigned i = 0; i < selection.count; ++i) {
            const auto cpu = selection.cpus[i];
            assert(cpu < 131 && cpu != 64);
            reached[cpu] = true;
        }
    }
    assert(reached[0] && reached[65] && reached[128] && reached[130]);
    PeerCursor candidates[12]{};
    uint64_t visited[12]{};
    for (unsigned round = 0; round < 64; ++round)
        for (unsigned task = 0; task < 12; ++task) {
            const auto selection = peers(0, 0xffff, 0xf, candidates[task]);
            for (size_t i = 0; i < selection.count; ++i)
                visited[task] |= 1ull << selection.cpus[i];
        }
    for (auto mask : visited)
        assert(mask == 0xfffe);
    puts("Scheduler peers: bounded sparse/SMT/LLC rotations and complete donor coverage passed");
}
