// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/hardware_random.hpp>
#include <kernel/memory.hpp>

extern "C" char kernel_start[], kernel_end[];

namespace {
struct Layout {
    uintptr_t physical_delta;
    uintptr_t virtual_slide;
};

// The bootstrap has no per-CPU state or initialized generator. Follow the
// kernel's hardware trust order independently for each layout draw.
bool draw(uint64_t& word) {
    unsigned a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    if (b & (1u << 18))
        return kernel::random::hardware_word(true, word);
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    return (c & (1u << 30)) && kernel::random::hardware_word(false, word);
}
}

// Called at *link* addresses on the low stack after CPU admission. Only borrow
// boot data here. The assembly caller will copy .bss too and replace our alias.
extern "C" Layout x86_choose_layout(uintptr_t info, uintptr_t loaded_end) {
    using namespace kernel::memory;
    constexpr uintptr_t span = 2u << 20;
    const Range image{reinterpret_cast<uintptr_t>(kernel_start) - kernel_link_base,
                      reinterpret_cast<uintptr_t>(kernel_end) - kernel_link_base};
    Layout result{};
    uint64_t entropy;
    // Keep absolute signed 32-bit references representable and the exclusive
    // end below the wraparound boundary. Leave the fixed VGA page alone.
    const auto slots = ((1ull << 31) - image.end - 1) / span;
    if (TUNIX_KASLR && draw(entropy))
        result.virtual_slide = (1 + entropy % slots) * span;
    BootInfo boot;
    if (TUNIX_KASLR_PHYSICAL && !(info & 7) && info >= page_size && info < boot_address_limit &&
        boot.parse(reinterpret_cast<void*>(info), boot_address_limit - info) && draw(entropy))
        result.physical_delta =
            boot.relocate(image, {info, info + boot.size()}, loaded_end, entropy);
    return result;
}
