// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/xstate.hpp>
#include <cassert>
#include <initializer_list>
#include <cstdio>
#include <cstdint>
using namespace kernel::x86::xstate;

// Pure policy/layout checks need no SIMD execution. Verify dependent state
// bits and reject invalid sizes, overlaps, and unsupported component combinations.
int main() {
    Features f{true, true, true, true, true, true, false, 7};
    assert(select_mask(f) == 7); // Zen 1 / Skylake AVX2 state.
    f.avx2 = false;
    assert(select_mask(f) == 7); // AVX2 adds no component.
    f.avx512 = true;
    f.supported = 0xe7;
    assert(select_mask(f) == 0xe7);
    f.supported |= (1ull << 17) | (1ull << 18) | (1ull << 9);
    assert(select_mask(f) == 0xe7); // Do not enable AMX/PKRU implicitly.
    for (auto missing : {2, 5, 6, 7}) {
        f.supported = 0xe7 & ~(1ull << missing);
        assert(select_mask(f) == (missing == 2 ? 3 : 7));
    }
    f.supported = 0xe7;
    f.avx = false;
    assert(select_mask(f) == 3);
    f.avx = true;
    f.xsave = false;
    assert(select_mask(f) == 0);
    f.xsave = true;
    f.supported = 1;
    assert(select_mask(f) == 0);
    Component c[component_count]{};
    c[2] = {256, 576, false};
    c[5] = {64, 1088, false};
    c[6] = {512, 1152, false};
    c[7] = {1024, 1664, false};
    assert(valid_layout(3, 576, c));
    assert(valid_layout(7, 832, c));
    assert(valid_layout(0xe7, 2688, c));
    c[7].offset = 8192;
    assert(valid_layout(0xe7, 9216, c));
    assert(!valid_layout(0xe7, 9217, c));
    c[7].offset = 1664;
    assert(!valid_layout(0xe3, 2688, c));
    assert(!valid_layout(0x27, 2688, c));
    assert(!valid_layout(0xe7, 2687, c));
    assert(!valid_layout(0xe7, UINT32_MAX, c));
    c[7].offset = 1600;
    assert(!valid_layout(0xe7, 2688, c));
    c[7].offset = UINT32_MAX;
    assert(!valid_layout(0xe7, 2688, c));
    c[7].offset = 1664;
    c[7].bytes = UINT32_MAX;
    assert(!valid_layout(0xe7, 2688, c));
    c[7].bytes = 1024;
    c[7].supervisor = true;
    assert(!valid_layout(0xe7, 2688, c));
    assert(!valid_layout(0x207, 832, c));
    c[7] = {1024, 1664, false, true};
    c[5].align64 = c[6].align64 = true;
    assert(compact_layout(0xe7, c) == 2432);
    assert(c[5].offset == 832 && c[6].offset == 896 && c[7].offset == 1408);
    assert(valid_layout(0xe7, 2432, c));
    f = Features{true, true, true, true, true, true, true, 0x2e7};
    f.pku = true;
    assert(select_mask(f) == 0x2e7);
    f.supported &= ~(1ull << 9);
    assert(select_mask(f) == 0xe7);
    c[9] = {8, 2688, false};
    assert(valid_layout(0x2e7, 2696, c));
    assert(compact_layout(0x2e7, c) == 2440);
    assert(c[9].offset == 2432);
    assert(valid_layout(0x2e7, 2440, c));
    c[9].supervisor = true;
    assert(!valid_layout(0x2e7, 2440, c));
    c[7].bytes = UINT32_MAX;
    assert(compact_layout(0xe7, c) == 0);
    std::puts("PASS: xstate feature dependencies, AVX-512 selection and discovered layouts");
}
