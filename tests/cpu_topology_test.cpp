// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_topology.hpp>
#include <cassert>
#include <cstdio>
#include <map>
#include <utility>

using namespace kernel::x86::topology;
using Leaves = std::map<std::pair<uint32_t, uint32_t>, Registers>;

Leaves fixture(bool amd, uint32_t apic) {
    Leaves l;
    l[{0, 0}] = amd ? Registers{0x1f, 0x68747541, 0x444d4163, 0x69746e65}
                    : Registers{0x1f, 0x756e6547, 0x6c65746e, 0x49656e69};
    l[{0x80000000, 0}].a = 0x8000001e;
    l[{0x80000001, 0}].c = 1u << 22;
    l[{0x8000001e, 0}] = {apic, 1u << 8, 0, 0};
    l[{0x80000008, 0}].c = (5u << 12) | 31;
    l[{0x1f, 0}] = {1, 2, 1u << 8, apic};
    l[{0x1f, 1}] = {4, 16, 2u << 8, apic};
    l[{0x1f, 2}] = {5, 32, 5u << 8, apic};
    // Two 16-thread LLCs in one package; 64-byte lines, 16 ways, 32768 sets.
    const auto cache = amd ? 0x8000001du : 4u;
    l[{cache, 0}] = {3 | (3u << 5) | (15u << 14), 63 | (15u << 22), 32767, 0};
    return l;
}

Description decode(Leaves l, uint32_t apic) {
    return describe([&](uint32_t leaf, uint32_t sub) { return l[{leaf, sub}]; }, apic);
}

int main() {
    assert(width(1) == 0 && width(2) == 1 && width(3) == 2 && width(4096) == 12);
    for (bool amd : {false, true}) {
        auto l = fixture(amd, 0x120);
        auto d = decode(l, 0x120);
        assert(d.core_known && d.package_known && d.cache_known);
        assert(d.smt_shift == 1 && d.package_shift == 5 && d.llc_shift == 4);
        assert(d.llc_bytes == 32ull * 1024 * 1024);
        l[{0x1f, 1}].d++;
        assert(!decode(l, 0x120).core_known);
        l = fixture(amd, 0x120);
        l[{0x1f, 2}].a = 0;
        assert(!decode(l, 0x120).core_known);
        l = fixture(amd, 0x120);
        // Non-power-of-two sharing reserves the next power-of-two ID range.
        l[{amd ? 0x8000001du : 4u, 0}].a = 3 | (3u << 5) | (11u << 14);
        assert(decode(l, 0x120).llc_shift == 4);
        // Cache enumeration must terminate within the bounded decoder budget.
        for (unsigned i = 0; i < 32; ++i)
            l[{amd ? 0x8000001du : 4u, i}] = l[{amd ? 0x8000001du : 4u, 0}];
        assert(!decode(l, 0x120).cache_known);
    }
    auto amd = fixture(true, 0x120);
    for (unsigned i = 0; i < 3; ++i)
        amd.erase({0x1f, i});
    auto d = decode(amd, 0x120); // AMD extended topology fallback.
    assert(d.core_known && d.cache_known && d.smt_shift == 1 && d.package_shift == 5);
    amd[{0x80000001, 0}].c = 0;
    d = decode(amd, 0x120);
    assert(!d.core_known && !d.cache_known);
    auto intel = fixture(false, 0x120);
    for (unsigned i = 0; i < 3; ++i) {
        intel[{0xb, i}] = intel[{0x1f, i}];
        intel.erase({0x1f, i});
    }
    assert(decode(intel, 0x120).core_known); // Legacy extended topology leaf.

    Description rows[4];
    Group out[4];
    const uint32_t ids[] = {0x120, 0x121, 0x130, 0x132};
    for (unsigned i = 0; i < 4; ++i)
        rows[i] = decode(fixture(true, ids[i]), ids[i]);
    assert(groups(rows, out, 4, 4));
    assert(out[0].siblings == 3 && out[1].siblings == 3);
    assert(out[2].siblings == 4 && out[3].siblings == 8);
    assert(out[0].llc == 3 && out[1].llc == 3 && out[2].llc == 12 && out[3].llc == 12);
    rows[1].llc_shift = 5; // Overlap with incompatible grouping cannot be accepted.
    assert(groups(rows, out, 4, 4));
    for (unsigned i = 0; i < 4; ++i)
        assert(!out[i].cache_known && out[i].llc == (1ull << i));
    rows[1] = rows[0];
    assert(!groups(rows, out, 4, 4));
    rows[1].apic++;
    rows[1].llc_shift = 32;
    assert(!groups(rows, out, 4, 4));
    Description wide[130]{};
    Group masks[130 * 3]{};
    for (unsigned i = 0; i < 130; ++i) {
        wide[i].apic = i;
        wide[i].core_known = wide[i].cache_known = true;
        wide[i].smt_shift = 1;
        wide[i].llc_shift = 7;
    }
    assert(groups(wide, masks, 130, 390));
    assert(masks[64 * 3 + 1].siblings == 3 && masks[64 * 3].llc == UINT64_MAX);
    assert(masks[129 * 3 + 2].siblings == 3 && !masks[129 * 3 + 1].llc);
    assert(!groups(rows, out, 0, 4) && !groups(rows, out, 65, 4));
    puts("CPU topology tests passed");
}
