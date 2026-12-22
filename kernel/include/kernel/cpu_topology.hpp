// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::x86::topology {
struct Registers {
    uint32_t a = 0, b = 0, c = 0, d = 0;
};

struct Description {
    uint32_t apic = 0;
    unsigned smt_shift = 0, package_shift = 0, llc_shift = 0, llc_level = 0;
    uint64_t llc_bytes = 0;
    bool core_known = false, package_known = false, cache_known = false;
};

constexpr unsigned width(uint32_t count) {
    unsigned result = 0;
    for (uint32_t value = count - 1; value; value >>= 1)
        ++result;
    return result;
}

/// Bounded CPUID decoder shared with host tests. APIC bit widths describe ID
/// space, not dense CPU indexes or the number of online processors.
template <typename Read> Description describe(Read read, uint32_t apic) {
    Description result;
    result.apic = apic;
    const auto basic = read(0, 0);
    const auto extended = read(0x80000000, 0).a;
    const bool amd = basic.b == 0x68747541 && basic.d == 0x69746e65 && basic.c == 0x444d4163;
    const bool intel = basic.b == 0x756e6547 && basic.d == 0x49656e69 && basic.c == 0x6c65746e;
    const bool topoext = amd && extended >= 0x8000001e && (read(0x80000001, 0).c & (1u << 22));
    uint32_t leaf = 0;
    if (basic.a >= 0x1f && (read(0x1f, 0).b & 0xffff))
        leaf = 0x1f;
    else if (basic.a >= 0xb && (read(0xb, 0).b & 0xffff))
        leaf = 0xb;
    if (leaf) {
        bool terminated = false, valid = true, smt = false;
        unsigned previous = 0;
        for (unsigned i = 0; i < 32; ++i) {
            const auto r = read(leaf, i);
            const auto type = (r.c >> 8) & 0xff;
            if (!type || !(r.b & 0xffff)) {
                terminated = true;
                break;
            }
            const auto shift = r.a & 31;
            if (r.d != apic || shift < previous || (r.b & 0xffff) > (1ull << shift))
                valid = false;
            if (type == 1) {
                if (smt || i != 0)
                    valid = false;
                smt = true;
                result.smt_shift = shift;
            }
            previous = shift;
        }
        result.core_known = result.package_known = terminated && valid && smt;
        result.package_shift = previous;
    } else if (topoext) {
        const auto r = read(0x8000001e, 0);
        const auto sizes = read(0x80000008, 0).c;
        result.smt_shift = width(((r.b >> 8) & 0xff) + 1);
        result.package_shift = (sizes >> 12) & 15;
        if (!result.package_shift)
            result.package_shift = width((sizes & 0xff) + 1);
        result.core_known = result.package_known =
            r.a == apic && result.package_shift >= result.smt_shift;
    }
    const uint32_t cache_leaf = topoext ? 0x8000001d : (intel && basic.a >= 4 ? 4 : 0);
    if (!cache_leaf)
        return result;
    bool terminated = false, valid = true;
    for (unsigned i = 0; i < 32; ++i) {
        const auto r = read(cache_leaf, i);
        const auto type = r.a & 31;
        if (!type) {
            terminated = true;
            break;
        }
        if (type > 3) {
            valid = false;
            continue;
        }
        const unsigned level = (r.a >> 5) & 7;
        if (!level)
            valid = false;
        if (type == 2 || level < result.llc_level)
            continue; // Instruction-only caches are not data-locality domains.
        const unsigned shift = width(((r.a >> 14) & 0xfff) + 1);
        const uint64_t geometry =
            uint64_t((r.b & 0xfff) + 1) * (((r.b >> 12) & 0x3ff) + 1) * ((r.b >> 22) + 1);
        const uint64_t sets = uint64_t(r.c) + 1;
        if (geometry > UINT64_MAX / sets ||
            (result.package_known && shift > result.package_shift) ||
            (result.core_known && shift < result.smt_shift)) {
            valid = false;
            continue;
        }
        if (level == result.llc_level)
            valid = false; // Ambiguous data/unified cache at the same highest level.
        result.llc_level = level;
        result.llc_shift = shift;
        result.llc_bytes = geometry * sets;
    }
    result.cache_known = valid && terminated && result.llc_level != 0;
    return result;
}

struct Group {
    uint64_t siblings = 0, llc = 0;
    bool core_known = false, cache_known = false;
};

/// Fail closed independently for core and cache topology. Overlapping but
/// inconsistent descriptions must never publish asymmetric membership masks.
inline bool groups(const Description* rows, Group* out, size_t count, size_t entries) {
    const size_t words = count / 64 + bool(count % 64);
    if (!count || entries / words < count)
        return false;
    bool cores = true, caches = true;
    for (size_t i = 0; i < count; ++i) {
        if (rows[i].smt_shift > 31 || rows[i].package_shift > 31 || rows[i].llc_shift > 31)
            return false;
        cores &= rows[i].core_known;
        caches &= rows[i].cache_known;
        for (size_t j = 0; j < i; ++j) {
            if (rows[i].apic == rows[j].apic)
                return false;
            cores &= rows[i].smt_shift == rows[j].smt_shift;
            const auto& a = rows[i];
            const auto& b = rows[j];
            const auto wider = a.llc_shift > b.llc_shift ? a.llc_shift : b.llc_shift;
            if ((a.apic >> wider) == (b.apic >> wider))
                caches &= a.llc_shift == b.llc_shift && a.llc_level == b.llc_level &&
                          a.llc_bytes == b.llc_bytes;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        auto* masks = out + i * words;
        for (size_t w = 0; w < words; ++w)
            masks[w] = {0, 0, cores, caches};
        const uint64_t self = uint64_t(1) << (i % 64);
        masks[i / 64].siblings = masks[i / 64].llc = self;
        for (size_t j = 0; j < count; ++j) {
            if (cores && (rows[i].apic >> rows[i].smt_shift) == (rows[j].apic >> rows[j].smt_shift))
                masks[j / 64].siblings |= 1ull << (j % 64);
            if (caches &&
                (rows[i].apic >> rows[i].llc_shift) == (rows[j].apic >> rows[j].llc_shift))
                masks[j / 64].llc |= 1ull << (j % 64);
        }
    }
    return true;
}

void initialize(); // BSP after AP admission; immutable after release publication.
Group get(unsigned cpu, size_t word = 0); // Singleton/unknown before publication.
}
