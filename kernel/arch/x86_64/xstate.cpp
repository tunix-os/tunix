// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/xstate.hpp>
#include <tunix/cpu_features.h>
#include <kernel/cpu.hpp>
#include <kernel/debug.hpp>
#include <kernel/x86_io.hpp>
// This translation unit is compiled with -mgeneral-regs-only. No C++ may run
// between a state restore and the assembly return using SIMD implicitly.
extern "C" {
uint32_t x86_xstate_mode = 0; // 0=FXSAVE64, 1=XSAVE64, 2=XSAVEOPT64, 3=XSAVEC64.
uint32_t x86_xstate_bytes = kernel::x86::xstate::initial_bytes;
uint64_t x86_xstate_mask = 3;
uint32_t x86_fsgsbase = 0;
alignas(64) uint8_t x86_initial_xstate[kernel::x86::xstate::initial_bytes];
}

namespace kernel::x86::xstate {
namespace {
struct Cpuid {
    uint32_t a, b, c, d;
};

Cpuid cpuid(uint32_t leaf, uint32_t sub = 0) {
    Cpuid r;
    asm volatile("cpuid" : "=a"(r.a), "=b"(r.b), "=c"(r.c), "=d"(r.d) : "a"(leaf), "c"(sub));
    return r;
}

bool use_avx2;
uint64_t user_features = UINT64_MAX;
uint32_t component_sizes[component_count], component_offsets[component_count];

// Query hardware state support before enabling OSXSAVE/XCR0. AVX instruction
// support and storage-component support are checked separately.
Features detect() {
    const auto top = cpuid(0).a;
    const auto one = cpuid(1), seven = top >= 7 ? cpuid(7) : Cpuid{};
    Features f;
    f.fxsr = (one.d & ((1u << 0) | (1u << 24) | (1u << 25) | (1u << 26))) ==
             ((1u << 0) | (1u << 24) | (1u << 25) | (1u << 26));
    f.xsave = top >= 0xd && (one.c & (1u << 26));
    if (f.xsave) {
        const auto d = cpuid(0xd);
        f.supported = d.a | uint64_t(d.d) << 32;
        f.xsaveopt = cpuid(0xd, 1).a & 1;
        f.xsavec = cpuid(0xd, 1).a & 2;
    }
    f.fsgsbase = seven.b & 1;
    f.pku = seven.c & (1u << 3);
    f.avx = one.c & (1u << 28);
    f.avx2 = seven.b & (1u << 5);
    f.avx512 = seven.b & (1u << 16);
    return f;
}
}

size_t bytes() {
    return x86_xstate_bytes;
}

uint64_t mask() {
    return x86_xstate_mask;
}

uint64_t userspace_features() {
    return __atomic_load_n(&user_features, __ATOMIC_ACQUIRE);
}

bool avx2() {
    return use_avx2;
}

bool fsgsbase() {
    return x86_fsgsbase;
}

size_t component_offset(unsigned i) {
    return i < component_count ? component_offsets[i] : 0;
}

size_t component_bytes(unsigned i) {
    return i < component_count ? component_sizes[i] : 0;
}

void initialize_image(void* image) {
    // The reset template ends at the XSAVE header. Clear the entire admitted
    // tail, even for components that XSAVEOPT can skip on the first save.
    __builtin_memcpy(image, x86_initial_xstate, initial_bytes);
    __builtin_memset(static_cast<uint8_t*>(image) + initial_bytes, 0, bytes() - initial_bytes);
}

// The BSP chooses one backend and image layout for the whole kernel. APs
// validate that choice so a migrating thread can keep the same saved image.
void initialize_local() {
    const auto f = detect();
    if (!f.pku || !(f.supported & (1ull << 9)))
        debug::panic("xstate", "PKU and PKRU state required");
    if (!f.fxsr)
        debug::panic("xstate", "FPU/FXSR/SSE2 required");

    const bool bsp = current_cpu().id.value == 0;
    if (bsp) {
        const auto selected = TUNIX_FORCE_FXSAVE ? 0 : select_mask(f);
        x86_xstate_mask = selected ? selected : 3;
        x86_xstate_mode = selected ? (f.xsaveopt && !TUNIX_FORCE_XSAVE ? 2 : 1) : 0;
        if (selected && (TUNIX_FORCE_XSAVEC || (!f.xsaveopt && !TUNIX_FORCE_XSAVE && f.xsavec))) {
            if (!f.xsavec)
                debug::panic("xstate", "forced XSAVEC unavailable");
            x86_xstate_mode = 3;
        }
        x86_fsgsbase = f.fsgsbase && !TUNIX_FORCE_MSR_TLS;
        use_avx2 = (x86_xstate_mask & 4) && f.avx2;
        x86_initial_xstate[0] = 0x7f;
        x86_initial_xstate[1] = 3; // FCW: all masked, nearest.
        x86_initial_xstate[24] = 0x80;
        x86_initial_xstate[25] = 0x1f; // MXCSR.
        x86_initial_xstate[512] =
            x86_xstate_mode ? 3 : 0; // Initialized x87/SSE, other components in init state.
        if (x86_xstate_mode == 3) {
            const auto compacted = (1ull << 63) | mask();
            for (unsigned i = 0; i < 8; ++i)
                x86_initial_xstate[520 + i] = compacted >> (i * 8);
        }
    } else if ((x86_xstate_mode && (select_mask(f) & mask()) != mask()) ||
               (x86_xstate_mode == 2 && !f.xsaveopt) || (x86_fsgsbase && !f.fsgsbase) ||
               (x86_xstate_mode == 3 && !f.xsavec) || (use_avx2 && !f.avx2)) {
        debug::panic("xstate", "AP lacks the selected common execution state");
    }

    const auto seven = cpuid(7);
    const uint32_t vector512 = (1u << 16) | (1u << 30) | (1u << 31);
    // libc's vector copies need only F, BW and VL. A binary built for
    // x86-64-v4 can also use DQ (bit 17) and CD (bit 28) unconditionally.
    const uint32_t extra_v4 = (1u << 17) | (1u << 28);
    const bool vectors = use_avx2 && (mask() & 0xe6) == 0xe6 && (seven.b & vector512) == vector512;
    const uint64_t usable = (use_avx2 ? TU_CPU_AVX2 : 0) | (vectors ? TU_CPU_AVX512 : 0) |
                            ((vectors && (seven.b & extra_v4) == extra_v4) ? TU_CPU_X86_64_V4 : 0) |
                            ((seven.b & (1u << 9)) ? TU_CPU_ERMS : 0) |
                            ((seven.d & (1u << 4)) ? TU_CPU_FSRM : 0);
    __atomic_fetch_and(&user_features, usable, __ATOMIC_RELEASE);

    // Enable architectural controls before executing XSETBV or restoring an
    // extended image. Diagnostic backends deliberately keep disabled controls clear.
    uint64_t cr4;
    asm volatile("mov %%cr4,%0" : "=r"(cr4));
    cr4 |= 1ull << 22; // CR4.PKE, including the diagnostic FXSAVE backend.
    cr4 &= ~((1ull << 18) | (1ull << 16));
    if (x86_xstate_mode)
        cr4 |= 1ull << 18;
    if (x86_fsgsbase)
        cr4 |= 1ull << 16;
    asm volatile("mov %0,%%cr4" : : "r"(cr4) : "memory");
    if (x86_xstate_mode) {
        asm volatile("xsetbv"
                     :
                     : "c"(0), "a"(uint32_t(mask())), "d"(uint32_t(mask() >> 32))
                     : "memory");
        auto size = cpuid(0xd).b;
        if (size < initial_bytes)
            debug::panic("xstate", "invalid XSAVE area size");

        // CPUID component offsets describe the standard layout. XSAVEC packs
        // the enabled components in order with each advertised alignment.
        Component components[component_count]{};
        for (unsigned i = 2; i < component_count; ++i) {
            if (!(mask() & (1ull << i)))
                continue;
            const auto c = cpuid(0xd, i);
            components[i] = {c.a, c.b, bool(c.c & 1), bool(c.c & 2)};
        }
        if (x86_xstate_mode == 3)
            size = compact_layout(mask(), components);
        if (!valid_layout(mask(), size, components))
            debug::panic("xstate", "invalid XSAVE component layout");
        if (bsp)
            x86_xstate_bytes = size;
        else if (size != bytes())
            debug::panic("xstate", "AP XSAVE layout differs");
        for (unsigned i = 2; i < component_count; ++i) {
            if (!(mask() & (1ull << i)))
                continue;
            const auto c = components[i];
            if (bsp) {
                component_sizes[i] = c.bytes;
                component_offsets[i] = c.offset;
            } else if (component_sizes[i] != c.bytes || component_offsets[i] != c.offset)
                debug::panic("xstate", "AP XSAVE component differs");
        }
    }

    x86_xstate_restore(x86_initial_xstate);
    // Called before IDT installation; no optional instructions precede enablement.
    KLOG(info, "xstate", "save=%s bytes=%u mask=%x AVX2=%u TLS=%s",
         x86_xstate_mode == 3   ? "XSAVEC"
         : x86_xstate_mode == 2 ? "XSAVEOPT"
         : x86_xstate_mode      ? "XSAVE"
                                : "FXSAVE",
         uint64_t(bytes()), mask(), uint64_t(use_avx2), x86_fsgsbase ? "FSGSBASE" : "MSR");
}
}
