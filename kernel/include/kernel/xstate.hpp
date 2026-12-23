// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::x86::xstate {
uint64_t userspace_features(); // Intersection across admitted CPUs; published before userspace.

// Architectural FXSAVE region and XSAVE header. Disabled or initial
// extended components need no backing in the canonical reset image.
constexpr size_t initial_bytes = 512 + 64;
constexpr unsigned component_count = 10;

// Offsets are shared with context_switch.S. The context owns a saved stack
// and an aligned image; active kernel GS is CPU-local and is never migrated.
struct Context {
    uintptr_t stack = 0;
    void* image = nullptr;
    uint64_t fs_base = 0, user_gs_base = 0;
    uint64_t cr3 = 0;         // Always PCID 0; loading a different root flushes translations.
    uint64_t user_ssp = 0;    // Explicit PL3_SSP; CET policy is immutable per CPU.
    uintptr_t kernel_ssp = 0; // Restore-token address when suspended.
};

static_assert(offsetof(Context, image) == 8 && offsetof(Context, fs_base) == 16 &&
              offsetof(Context, user_gs_base) == 24 && offsetof(Context, cr3) == 32 &&
              offsetof(Context, user_ssp) == 40 && offsetof(Context, kernel_ssp) == 48 &&
              sizeof(Context) == 56);

struct Features {
    bool fxsr = false, xsave = false, xsaveopt = false, fsgsbase = false;
    bool avx = false, avx2 = false, avx512 = false;
    uint64_t supported = 0;
    bool xsavec = false;
    bool pku = false;
};

// Pure selection policy, also exercised by host tests. AVX2 needs no extra state.
constexpr uint64_t select_mask(const Features& f) {
    if (!f.xsave || (f.supported & 3) != 3)
        return 0;
    uint64_t mask = 3;
    if (f.avx && (f.supported & 4))
        mask |= 4;
    if (f.avx512 && (mask & 4) && (f.supported & 0xe0) == 0xe0)
        mask |= 0xe0;
    if (f.pku && (f.supported & (1ull << 9)))
        mask |= 1ull << 9;
    return mask;
}

struct Component {
    uint32_t bytes = 0, offset = 0;
    bool supervisor = false, align64 = false;
};

// XSAVEC stores selected components consecutively after the 576-byte
// legacy/header prefix. Honor each component's CPUID alignment requirement.
constexpr uint32_t compact_layout(uint64_t mask, Component (&components)[component_count]) {
    uint32_t end = initial_bytes;
    for (unsigned i = 2; i < component_count; ++i) {
        if (!(mask & (1ull << i)))
            continue;
        auto& c = components[i];
        if (c.align64) {
            if (end > UINT32_MAX - 63)
                return 0;
            end = (end + 63) & ~63u;
        }
        if (!c.bytes || c.supervisor || c.bytes > UINT32_MAX - end)
            return 0;
        c.offset = end;
        end += c.bytes;
    }
    return end;
}

// Reject unsupported components, overlapping storage, and incomplete AVX-512
// dependencies before any instruction reads or writes the state image.
constexpr bool valid_layout(uint64_t mask, uint32_t bytes,
                            const Component (&components)[component_count]) {
    if ((mask & 3) != 3 || (mask & ~0x2e7ull) || bytes < initial_bytes)
        return false;
    if ((mask & 0xe0) && (mask & 0xe7) != 0xe7)
        return false;
    uint32_t end = initial_bytes;
    for (unsigned i = 2; i < component_count; ++i) {
        if (!(mask & (1ull << i)))
            continue;
        const auto c = components[i];
        if (!c.bytes || c.offset < end || c.offset > bytes || c.bytes > bytes - c.offset ||
            c.supervisor)
            return false;
        end = c.offset + c.bytes;
    }
    return end == bytes;
}

// PKRU is thread state even before public protection-key allocation exists.
// Key 0 remains usable in the initial environment and in signal handlers.
inline uint32_t read_pkru() {
    uint32_t value, unused;
    asm volatile("rdpkru" : "=a"(value), "=d"(unused) : "c"(0));
    return value;
}

inline void write_pkru(uint32_t value) {
    asm volatile("wrpkru" : : "a"(value), "c"(0), "d"(0) : "memory");
}

void initialize_local(); // Before installing this CPU's IDT, IF clear.
size_t bytes();
uint64_t mask();
bool avx2();
bool fsgsbase();
size_t component_offset(unsigned component);
size_t component_bytes(unsigned component);

/** Reset a private 64-byte-aligned image of bytes() resident bytes.
 * Use after initialize_local(), before publishing the thread or resuming it
 * with a new image. Does not change the executing CPU's live registers.
 */
void initialize_image(void* image);
}

extern "C" void x86_switch_context(kernel::x86::xstate::Context* old_context,
                                   kernel::x86::xstate::Context* new_context);

// Persistent images are initialized and may use XSAVEOPT. Full saves are
// for fresh/transient images and must not skip modified-state storage.
extern "C" void x86_xstate_save(void* image);
extern "C" void x86_xstate_save_full(void* image);
extern "C" void x86_xstate_restore(const void* image);
