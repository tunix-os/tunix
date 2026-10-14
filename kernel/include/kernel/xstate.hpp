#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::x86::xstate {
constexpr size_t maximum_bytes = 4096; // x87/SSE/AVX/AVX-512 only; no AMX/MPX/PKRU.

// Offsets are shared with context_switch.S. The context owns a saved stack
// and an aligned image; active kernel GS is CPU-local and is never migrated.
struct Context {
    uintptr_t stack = 0;
    void* image = nullptr;
    uint64_t fs_base = 0, user_gs_base = 0;
    uint64_t cr3 = 0; // Always PCID 0; loading a different root flushes translations.
};

static_assert(offsetof(Context, image) == 8 && offsetof(Context, fs_base) == 16 &&
              offsetof(Context, user_gs_base) == 24 && offsetof(Context, cr3) == 32 &&
              sizeof(Context) == 40);

struct Features {
    bool fxsr = false, xsave = false, xsaveopt = false, fsgsbase = false;
    bool avx = false, avx2 = false, avx512 = false;
    uint64_t supported = 0;
    bool xsavec = false;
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
    return mask;
}

struct Component {
    uint32_t bytes = 0, offset = 0;
    bool supervisor = false, align64 = false;
};

// XSAVEC stores selected components consecutively after the 576-byte
// legacy/header prefix. Honor each component's CPUID alignment requirement.
constexpr uint32_t compact_layout(uint64_t mask, Component (&components)[8]) {
    uint32_t end = 576;
    for (unsigned i = 2; i < 8; ++i) {
        if (!(mask & (1ull << i)))
            continue;
        auto& c = components[i];
        if (c.align64)
            end = (end + 63) & ~63u;
        if (!c.bytes || c.supervisor || c.bytes > maximum_bytes - end)
            return 0;
        c.offset = end;
        end += c.bytes;
    }
    return end;
}

// Reject unsupported components, overlapping storage, and incomplete AVX-512
// dependencies before any instruction reads or writes the state image.
constexpr bool valid_layout(uint64_t mask, uint32_t bytes, const Component (&components)[8]) {
    if ((mask & 3) != 3 || (mask & ~0xe7ull) || bytes < 576 || bytes > maximum_bytes)
        return false;
    if ((mask & 0xe0) && (mask & 0xe7) != 0xe7)
        return false;
    uint32_t end = 576;
    for (unsigned i = 2; i < 8; ++i) {
        if (!(mask & (1ull << i)))
            continue;
        const auto c = components[i];
        if (!c.bytes || c.offset < end || c.offset > bytes || c.bytes > bytes - c.offset ||
            c.supervisor)
            return false;
        end = c.offset + c.bytes;
    }
    return true;
}

void initialize_local(); // Before installing this CPU's IDT, IF clear.
size_t bytes();
uint64_t mask();
bool avx2();
bool fsgsbase();
size_t component_offset(unsigned component);
size_t component_bytes(unsigned component);
void initialize_image(void* image); // bytes() writable bytes, 64-byte aligned.
}

extern "C" void x86_switch_context(kernel::x86::xstate::Context* old_context,
                                   kernel::x86::xstate::Context* new_context);

// Persistent images are initialized and may use XSAVEOPT. Full saves are
// for fresh/transient images and must not skip modified-state storage.
extern "C" void x86_xstate_save(void* image);
extern "C" void x86_xstate_save_full(void* image);
extern "C" void x86_xstate_restore(const void* image);
