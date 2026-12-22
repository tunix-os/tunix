// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix_build_version.h>
#include <kernel/console.hpp>
#include <kernel/display.hpp>
#include <kernel/debug.hpp>
#include <kernel/memory.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/heap.hpp>
#include <kernel/x86_memory.hpp>
#include <kernel/process.hpp>
#include <kernel/diagnostic.hpp>

extern "C" char kernel_start[], kernel_end[], kernel_phys_start[], bootstrap_end[],
    kernel_load_start[];

namespace kernel::memory {
namespace {
BootInfo boot;
Range boot_range;
}

Range kernel_image() {
    return {reinterpret_cast<uintptr_t>(kernel_start) - kernel_base,
            reinterpret_cast<uintptr_t>(kernel_end) - kernel_base};
}

uintptr_t kernel_link_address(uintptr_t address) {
    const auto start = reinterpret_cast<uintptr_t>(kernel_start);
    if (address < start || address >= reinterpret_cast<uintptr_t>(kernel_end))
        return 0;
    return kernel_link_base + reinterpret_cast<uintptr_t>(kernel_load_start) + (address - start);
}

const BootInfo& boot_information() {
    return boot;
}

Range boot_storage() {
    return boot_range;
}

// Memory initialization is staged: validate loader data, establish a low-RAM
// allocator, replace bootstrap paging, then expand allocator metadata.
bool initialize(uintptr_t boot_info) {
    diagnostic::checkpoint("02 Multiboot memory map");
    if ((boot_info & 7) || boot_info < page_size || boot_info >= boot_address_limit)
        return false;
    if (!boot.parse(reinterpret_cast<const void*>(boot_info), boot_address_limit - boot_info)) {
        KLOG(error, "mm", "invalid or missing Multiboot2 memory map");
        return false;
    }
    const Range kernel = kernel_image();
    const Range bootstrap{reinterpret_cast<uintptr_t>(kernel_phys_start),
                          reinterpret_cast<uintptr_t>(bootstrap_end)};
    const Range info{boot_info, boot_info + boot.size()};
    boot_range = info;
    if (boot.overlaps_framebuffer(bootstrap) || boot.overlaps_framebuffer(kernel) ||
        boot.overlaps_framebuffer(info))
        return false;
    diagnostic::checkpoint("03 bootstrap page allocator");
    if (!pages.initialize(boot, kernel, info, bootstrap))
        return false;
    diagnostic::checkpoint("04 permanent paging");
    if (!x86::initialize_paging(boot, info)) {
        KLOG(error, "mm", "paging setup failed (NX/PAT, physical layout, or table memory)");
        return false;
    }
    process::initialize_kernel_space(kernel_root());
    // The lower-half identity mapping is now gone. Rebase the retained boot view.
    if (!boot.parse(physical_pointer({boot_info}), info.end - info.begin))
        return false;

    // Diagnostic output must precede high-memory allocator expansion. The
    // permanent map already owns the framebuffer, even above the first 4 GiB.
    if constexpr (TUNIX_DIAGNOSTIC_BOOT) {
        diagnostic::checkpoint("05 framebuffer initialization");
        if (!display::initialize(boot))
            return false;
        diagnostic::display_ready();
    }
    diagnostic::checkpoint("06 full-memory allocator metadata");
    auto limit = (boot.ram_end() + page_size - 1) & ~(page_size - 1);
    if (limit < physical_limit)
        limit = physical_limit;

    // Metadata itself is allocated before expansion and remains reserved in
    // the rebuilt ownership bitmap; otherwise the allocator could reuse it.
    const auto bytes = PageAllocator::metadata_bytes(limit);
    const auto count = (bytes + page_size - 1) / page_size;
    const auto metadata = pages.allocate(count);
    if (!metadata || !pages.expand(boot, kernel, info, physical_pointer({metadata}), bytes, limit))
        return false;
    if (!TUNIX_DIAGNOSTIC_BOOT && !display::initialize(boot)) {
        KLOG(error, "boot", "no supported boot display");
        return false;
    }
    diagnostic::checkpoint("07 memory and display ready");
    console::write("Hello world from tunix (x86_64 kernel)!\n");
    // Keep the actual slide out of the public boot log.
    const auto loaded = reinterpret_cast<uintptr_t>(kernel_load_start);
    const auto linked = kernel_link_base + loaded;
    KLOG(info, "mm", "kernel placement virtual=%s physical=%s",
         reinterpret_cast<uintptr_t>(kernel_start) != linked
             ? "randomized"
             : (TUNIX_KASLR ? "entropy unavailable" : "debug"),
         kernel.begin != loaded ? "randomized" : "loader");
    console::printf("Tunix %s\n", TUNIX_BUILD_VERSION);
    console::printf("tunix: firmware=%s display=%s\n", boot.efi() ? "UEFI" : "BIOS",
                    boot.framebuffer().bytes && boot.framebuffer().type == 1 ? "RGB" : "VGA");
    if constexpr (TUNIX_SELF_TESTS) {
        if (!x86::paging_self_test()) {
            KLOG(error, "mm", "paging permission self-test failed");
            return false;
        }
        // Ensure RAM outside the bootstrap mapping is actually usable, including
        // remapped RAM above the PCI hole on machines with more than 4 GiB.
        if (boot.ram_end() > physical_limit) {
            const auto minimum = boot.ram_end() > (1ull << 32) ? (1ull << 32) : physical_limit;
            const auto high = pages.allocate(1, 1, minimum);
            if (!high)
                return false;
            auto* pointer = static_cast<volatile uint64_t*>(physical_pointer({high}));
            if (!pointer)
                return false;
            *pointer = 0xfeedface12345678ull;
            if (*pointer != 0xfeedface12345678ull || !pages.release(high))
                return false;
            KLOG(info, "mm", "RAM above %u GiB verified", uint64_t(minimum >> 30));
        }
        // The high-frame release moves its shard cursor into high RAM; subsequent
        // frame requests can use that region for page tables and heap backing.
        if (!virtual_memory_self_test() || !heap_self_test())
            return false;
    }
#if defined(TUNIX_MM_FAULT_TEST)
#if TUNIX_MM_FAULT_TEST == 1
    asm volatile("movq (%0), %%rax" : : "r"(uint64_t(0)) : "rax", "memory");
#elif TUNIX_MM_FAULT_TEST == 2
    asm volatile("movb $0, (%0)" : : "r"(kernel_start) : "memory");
#elif TUNIX_MM_FAULT_TEST == 3
    const auto code = allocate_pages(1);
    if (!code.base)
        return false;
    *static_cast<volatile uint8_t*>(code.base) = 0xc3;
    reinterpret_cast<void (*)()>(code.base)();
#elif TUNIX_MM_FAULT_TEST == 4
    const auto stack = allocate_pages(2, true);
    if (!stack.base)
        return false;
    asm volatile("movq (%0), %%rax"
                 :
                 : "r"(static_cast<uint8_t*>(stack.base) - page_size)
                 : "rax", "memory");
#elif TUNIX_MM_FAULT_TEST == 5
    const auto pa = reinterpret_cast<uintptr_t>(kernel_start) - kernel_base;
    asm volatile("movb $0, (%0)" : : "r"(physical_pointer({pa})) : "memory");
#elif TUNIX_MM_FAULT_TEST == 6
    const auto allocation = allocate_pages(1);
    if (!allocation.base || !free_pages(allocation))
        return false;
    asm volatile("movq (%0), %%rax" : : "r"(allocation.base) : "rax", "memory");
#elif TUNIX_MM_FAULT_TEST == 7
    const auto frame = pages.allocate();
    if (!frame || !map_page({mapping_base}, {frame}, Access::read_write))
        return false;
    *reinterpret_cast<volatile uint64_t*>(mapping_base) = 1; // Populate a writable TLB entry.
    if (!protect_page({mapping_base}, Access::read_only))
        return false;
    asm volatile("movq $2, (%0)" : : "r"(mapping_base) : "memory");
#else
#error Unknown TUNIX_MM_FAULT_TEST
#endif
    console::write("mm: deliberate fault unexpectedly returned\n", console::Color::light_red);
    return false;
#endif
    KLOG(info, "mm",
         "higher-half paging, physical allocator, virtual memory and heap ready; self-test=%s",
         TUNIX_SELF_TESTS ? "passed" : "disabled");
    return true;
}
}
