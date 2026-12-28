// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/storage_profile.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/interrupts.hpp>
#include <kernel/x86_memory.hpp>
#include <kernel/cpu.hpp>
#include <kernel/smp.hpp>
#include <kernel/memory_lock.hpp>
#include <kernel/debug.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/x86_features.hpp>
#include <kernel/user_regions.hpp>
#include <new>

extern "C" char kernel_text_start[], kernel_text_end[], kernel_rodata_start[], kernel_rodata_end[],
    kernel_end[], stack_guard[];

namespace {
using namespace kernel::memory;
constexpr uint64_t present = 1, writable = 2, huge = 1ull << 7, nx = 1ull << 63;
constexpr uint64_t uncached = (1ull << 3) | (1ull << 4);

// Software-only leaf tags describe managed extent ownership and boundaries.
// They let free_pages reject partial, mismatched, or borrowed allocations.
constexpr uint64_t owned = 1ull << 9, first = 1ull << 10, last = 1ull << 11, guarded = 1ull << 52;
constexpr uint64_t address_mask = 0x000ffffffffff000ull;
constexpr size_t mapping_domains = 32, allocation_domains = allocation_arenas;
constexpr size_t arena_pages = allocation_pages / allocation_domains;
constexpr size_t legacy_domain = mapping_domains + allocation_domains;
constexpr size_t direct_domains = 15;
constexpr size_t domain_count = legacy_domain + 1 + direct_domains;

// Borrowed mappings are locked by PML4 branch; managed allocations use
// smaller VA arenas. A transaction acquires all intersected domains in order.
struct alignas(64) VmDomain {
    kernel::SpinLock lock;
    size_t hint = 0;
};

VmDomain domains[domain_count];
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
uint64_t shadow_split_pages = 0;
#endif

uint64_t domain_mask(uintptr_t va, size_t bytes = 1) {
    if (!bytes || bytes - 1 > UINTPTR_MAX - va)
        return 0;
    const auto end = va + bytes - 1;
    uint64_t mask = 0;
    if (va < mapping_end && end >= mapping_base) {
        const auto first = va > mapping_base ? (va - mapping_base) >> 39 : 0;
        const auto last = end < mapping_end ? (end - mapping_base) >> 39 : mapping_domains - 1;
        mask |= ((1ull << (last - first + 1)) - 1) << first;
    }
    constexpr auto allocation_end = allocation_base + allocation_pages * page_size;
    if (va < allocation_end && end >= allocation_base) {
        const auto first =
            va > allocation_base ? (va - allocation_base) / (arena_pages * page_size) : 0;
        const auto last = end < allocation_end ? (end - allocation_base) / (arena_pages * page_size)
                                               : allocation_domains - 1;
        mask |= ((1ull << (last - first + 1)) - 1) << (mapping_domains + first);
    }
    if (va < (1ull << 39))
        mask |= 1ull << legacy_domain;
    return mask;
}

VmBatch& batch() {
    return kernel::x86::current_cpu().vm_batch;
}

void unlock_vm() {
    for (auto mask = batch().domains; mask;) {
        const auto i = 63 - __builtin_clzll(mask);
        mask &= ~(1ull << i);
        --local_memory_pins();
        domains[i].lock.unlock();
    }
}

// Allow incoming IPIs while waiting for peer-owned domain locks. Mask IF
// again before walking tables or changing this CPU's transaction state.
void lock_vm() {
    if (kernel::smp::online_count() > 1)
        kernel::x86::enable_interrupts();
    for (auto mask = batch().domains; mask; mask &= mask - 1) {
        domains[__builtin_ctzll(mask)].lock.lock();
        ++local_memory_pins();
    }
    kernel::x86::disable_interrupts();
}

// Caller stays pinned, but holds no VM lock while waiting or reclaiming.
void complete_batch() {
    auto& b = batch();
    if (b.full || b.count) {
        kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::vm_shootdown);
        kernel::smp::shootdown(b.addresses, b.count, b.full);
    }
    b.full = false;
    b.count = 0;
    while (b.retired_count)
        release_frame(b.retired[--b.retired_count]);
}

void checkpoint_vm() {
    auto& current = batch();
    if (!current.preemptible || current.depth != 1)
        return;
    // Prepared frames and VA reservations remain privately owned. Detach the
    // CPU slot before a scheduling boundary; no page-table pointers survive.
    const auto domains = current.domains;
    const auto prepared_count = current.prepared_count;
    uint64_t prepared[3];
    for (size_t i = 0; i < prepared_count; ++i)
        prepared[i] = current.prepared[i];
    current.depth = 0;
    current.domains = 0;
    current.prepared_count = 0;
    kernel::x86::enable_interrupts();
    memory_checkpoint();
    kernel::x86::disable_interrupts();
    auto& resumed = batch();
    if (resumed.depth || resumed.prepared_count || resumed.count || resumed.retired_count)
        kernel::debug::panic("mm", "checkpoint found active VM slot");
    resumed.depth = 1;
    resumed.domains = domains;
    resumed.preemptible = true;
    resumed.prepared_count = prepared_count;
    for (size_t i = 0; i < prepared_count; ++i)
        resumed.prepared[i] = prepared[i];
}

// Separate table mutation from remote invalidation and reclamation. After
// any lock drop or checkpoint, callers must walk tables again from the root.
void sync_batch() {
    unlock_vm();
    complete_batch();
    checkpoint_vm();
    lock_vm();
}

void make_room() {
    // Called only before taking any page-table pointer. Lock reacquisition
    // requires a fresh walk; no parent pointers survive a shootdown wait.
    if (batch().retired_count > 124)
        sync_batch();
}

void retire_frame(uint64_t frame) {
    auto& b = batch();
    if (b.retired_count == 128)
        kernel::debug::panic("mm", "retirement batch overflow");
    b.retired[b.retired_count++] = frame;
}

// Nested operations may reuse already-held domains, but cannot expand the
// lock set. Only the outermost guard drains retirement and releases ownership.
class VmGuard {
    kernel::x86::IrqState flags_;

public:
    explicit VmGuard(uint64_t mask) : flags_(kernel::x86::irq_save()) {
        kernel::preempt::disable();
        ++local_memory_pins();
        if (batch().depth++ == 0) {
            batch().domains = mask;
            batch().preemptible = flags_.flags & (1ull << 9);
            lock_vm();
        } else if (mask & ~batch().domains)
            kernel::debug::panic("mm", "nested VM lock expansion");
    }

    VmGuard(const VmGuard&) = delete;
    VmGuard& operator=(const VmGuard&) = delete;

    ~VmGuard() {
        if (--batch().depth == 0) {
            unlock_vm();
            complete_batch();
            while (batch().prepared_count)
                release_frame(batch().prepared[--batch().prepared_count]);
            batch().domains = 0;
        }
        --local_memory_pins();
        kernel::preempt::enable();
        kernel::x86::irq_restore(flags_);
    }

    template <class Function> void outside(Function function) {
        unlock_vm();
        complete_batch();
        if (kernel::smp::online_count() > 1)
            kernel::x86::enable_interrupts();
        function();
        checkpoint_vm();
        kernel::x86::disable_interrupts();
        lock_vm();
    }
};

uint64_t root_address, physical_end;
Range retained_info;
uint64_t ap_address = 0;
bool active;
// Reuse the pure augmented range index; VM/backing fields are unused here.
// Metadata uses physical frames, avoiding recursive entry through the heap.
kernel::user::RegionIndex reservations[allocation_domains];
ManagedUsage managed_stats[allocation_domains];

struct Extent {
    kernel::user::Region ranges[allocation_domains];
};

static_assert(sizeof(Extent) <= page_size);

struct ExtentFrame {
    uint64_t frame;

    ~ExtentFrame() {
        if (frame)
            release_frame(frame);
    }
};

// Like managed RAM, device reservations survive VM lock drops during
// page-table construction and invalidation. Nodes precede the general heap.
struct DeviceExtent : kernel::user::Region {
    uint64_t metadata_frame = 0;
    bool published = false;
};

kernel::user::RegionIndex device_extents;
#if TUNIX_SELF_TESTS
size_t frame_budget = SIZE_MAX; // Boot self-test injects deterministic OOM.
#endif
uint64_t take_frame() {
#if TUNIX_SELF_TESTS
    if (!frame_budget)
        return 0;
    if (frame_budget != SIZE_MAX)
        --frame_budget;
#endif
    return allocate_frame();
}

uint64_t read_msr(uint32_t index) {
    uint32_t low, high;
    asm volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(index));
    return low | uint64_t(high) << 32;
}

void write_msr(uint32_t index, uint64_t value) {
    asm volatile("wrmsr"
                 :
                 : "c"(index), "a"(uint32_t(value)), "d"(uint32_t(value >> 32))
                 : "memory");
}

bool writable_context() {
    uint64_t flags;
    asm volatile("pushfq; popq %0" : "=r"(flags));
    const auto& cpu = kernel::x86::current_cpu();
    return active && !(flags & (1ull << 9)) && !cpu.interrupt_depth && !cpu.draining_work;
}

bool canonical(uintptr_t va) {
    return va <= 0x00007fffffffffffull || va >= 0xffff800000000000ull;
}

// Before runtime CR3 is installed, tables use bootstrap identity addresses.
// After activation, every table frame is reached through the RAM direct map.
uint64_t* table(uint64_t pa) {
    return reinterpret_cast<uint64_t*>((active ? direct_base : 0) + pa);
}

void zero_page(uint64_t pa) {
    auto* destination = table(pa);
    size_t words = page_size / sizeof(uint64_t);
    asm volatile("rep stosq" : "+D"(destination), "+c"(words) : "a"(uint64_t(0)) : "memory");
}

// Invalidate this CPU immediately and accumulate remote work. Overflow
// promotes the batch to a full flush instead of issuing per-page broadcasts.
void invalidate(uintptr_t va) {
    asm volatile("invlpg (%0)" : : "r"(va) : "memory");
    if (active) {
        auto& b = batch();
        if (b.count < 32)
            b.addresses[b.count++] = va;
        else
            b.full = true;
    }
}

void flush() {
    uint64_t current_root = root_address;
    if (active)
        asm volatile("mov %%cr3, %0" : "=r"(current_root));
    asm volatile("mov %0, %%cr3" : : "r"(current_root) : "memory");
    if (active)
        batch().full = true;
}

bool in(uintptr_t address, const char* begin, const char* end) {
    return address >= reinterpret_cast<uintptr_t>(begin) &&
           address < reinterpret_cast<uintptr_t>(end);
}

uint64_t kernel_flags(uintptr_t va) {
    if (va == reinterpret_cast<uintptr_t>(stack_guard) || kernel::x86::interrupt_stack_guard(va))
        return 0;
    if (in(va, kernel_text_start, kernel_text_end))
        return present;
    if (in(va, kernel_rodata_start, kernel_rodata_end))
        return present | nx;
    return present | writable | nx;
}

// The RAM alias must not bypass text/rodata write protection or stack guards.
// Direct-map copies of executable kernel pages are always non-executable.
uint64_t direct_flags(uint64_t pa) {
    if (!pa)
        return 0;
    if (pa >= reinterpret_cast<uintptr_t>(kernel_text_start) - kernel_base &&
        pa < reinterpret_cast<uintptr_t>(kernel_end) - kernel_base) {
        const auto flags = kernel_flags(kernel_base + pa);
        return flags ? flags | nx : 0;
    }
    return present | writable | nx;
}

// Return the first mapped leaf, which may be a huge page. The shift tells
// callers how much of the virtual address belongs to the leaf's offset.
uint64_t* find(uintptr_t va, unsigned& shift) {
    if (!root_address || !canonical(va))
        return nullptr;
    auto* entries = table(root_address);
    for (shift = 39; shift >= 12; shift -= 9) {
        auto* entry = &entries[(va >> shift) & 511];
        if (!(*entry & present))
            return nullptr;
        if (shift == 12 || (shift != 39 && (*entry & huge)))
            return entry;
        entries = table(*entry & address_mask);
    }
    return nullptr;
}

// Creates only missing tables. Any failed insertion rolls back its own tables.
// Count absent ancestors while locked; all walks restart after preparation.
size_t missing_tables(uintptr_t va, unsigned leaf_shift) {
    const auto* entries = table(root_address);
    for (unsigned shift = 39; shift > leaf_shift; shift -= 9) {
        const auto entry = entries[(va >> shift) & 511];
        if (entry & huge)
            return 0;
        if (!(entry & present))
            return (shift - leaf_shift) / 9;
        entries = table(entry & address_mask);
    }
    return 0;
}

// Reserve missing ancestor frames outside domain locks. Recount after
// relocking because another CPU may have created or retired those ancestors.
void prepare_tables(uintptr_t va, unsigned leaf_shift) {
    auto& b = batch();
    for (;;) {
        const auto needed = missing_tables(va, leaf_shift);
        if (b.prepared_count >= needed)
            return;
        unlock_vm();
        complete_batch();
        if (kernel::smp::online_count() > 1)
            kernel::x86::enable_interrupts();
        bool exhausted = false;
        while (b.prepared_count < needed) {
            const auto frame = take_frame();
            if (!frame) {
                exhausted = true;
                break;
            }
            zero_page(frame);
            b.prepared[b.prepared_count++] = frame;
        }
        kernel::x86::disable_interrupts();
        lock_vm();
        if (exhausted)
            return;
        // A peer may have installed or retired ancestors in the meantime.
    }
}

// Install from already-prepared frames during runtime. On failure, unlink
// only ancestors created by this insertion and retire them before reuse.
bool insert(uintptr_t va, uint64_t pa, uint64_t flags, unsigned leaf_shift = 12) {
    if (active) {
        make_room();
        prepare_tables(va, leaf_shift);
    }
    uint64_t* parents[3];
    uint64_t frames[3];
    size_t created = 0;
    auto* entries = table(root_address);
    for (unsigned shift = 39; shift > leaf_shift; shift -= 9) {
        auto* entry = &entries[(va >> shift) & 511];
        if (*entry & huge)
            return false;
        if (!(*entry & present)) {
            const auto frame =
                active ? (batch().prepared_count ? batch().prepared[--batch().prepared_count] : 0)
                       : take_frame();
            if (!frame) {
                for (size_t i = 0; i < created; ++i)
                    *parents[i] = 0;
                if (active)
                    flush();
                while (created) {
                    if (active)
                        retire_frame(frames[--created]);
                    else
                        pages.release(frames[--created]);
                }
                return false;
            }
            if (!active)
                zero_page(frame);
            parents[created] = entry;
            frames[created++] = frame;
            *entry = frame | present | writable;
        }
        entries = table(*entry & address_mask);
    }
    auto& entry = entries[(va >> leaf_shift) & 511];
    if (entry & present)
        return false;
    entry = pa | flags | (leaf_shift == 12 ? 0 : huge);
    if (active)
        invalidate(va);
    return true;
}

bool build_mapping(uintptr_t va, uint64_t pa, uint64_t flags, unsigned shift) {
    unsigned existing_shift;
    if (auto* entry = find(va, existing_shift)) {
        const uint64_t offset = va & ((1ull << existing_shift) - 1);
        return existing_shift >= shift && ((*entry & address_mask) + offset == pa) &&
               ((*entry ^ flags) & (writable | nx | uncached)) == 0;
    }
    return insert(va, pa, flags, shift);
}

void destroy_tables(uint64_t pa, unsigned shift = 39) {
    if (shift > 12) {
        auto* entries = table(pa);
        for (size_t i = 0; i < 512; ++i)
            if ((entries[i] & present) && !(entries[i] & huge))
                destroy_tables(entries[i] & address_mask, shift - 9);
    }
    pages.release(pa);
}

// Unlink the leaf first, then prune empty ancestors bottom-up. Readers may
// still cache those tables, so their frames enter the retirement batch.
bool remove(uintptr_t va) {
    make_room();
    uint64_t* parents[3];
    uint64_t frames[3];
    auto* entries = table(root_address);
    for (unsigned level = 0; level < 3; ++level) {
        auto* entry = &entries[(va >> (39 - level * 9)) & 511];
        if (!(*entry & present) || (*entry & huge))
            return false;
        parents[level] = entry;
        frames[level] = *entry & address_mask;
        entries = table(frames[level]);
    }
    auto& leaf = entries[(va >> 12) & 511];
    if (!(leaf & present))
        return false;
    leaf = 0;
    invalidate(va);
    for (int level = 2; level >= 0; --level) {
        // Private user roots borrow these PML4 entries. Their PDPT frames
        // remain permanent even when the last dynamic leaf disappears.
        if (level == 0 && va >= mapping_base && va < mapping_end)
            break;
        // Managed arenas own PML4 branches with permanent shared PDPTs.
        if (level == 0 && va >= allocation_base &&
            va < allocation_base + allocation_pages * page_size)
            break;
        bool empty = true;
        for (size_t i = 0; i < 512; ++i)
            if (entries[i] & present) {
                empty = false;
                break;
            }
        if (!empty)
            break;
        *parents[level] = 0;
        flush(); // Retire cached table references before recycling their frames.
        retire_frame(frames[level]);
        if (level)
            entries = table(frames[level - 1]);
    }
    return true;
}

bool dynamic_address(uintptr_t va) {
    return va >= mapping_base && va < device_mapping_base && !(va % page_size);
}

bool valid_access(Access access) {
    return access == Access::read_only || access == Access::read_write;
}

// Dynamic aliases may not weaken the fixed RAM mapping's protection or
// create conflicting WB/UC aliases. Device mappings borrow, rather than own, frames.
bool borrowed_allowed(uint64_t pa, Access access, Cache cache) {
    if (pa % page_size || pa >= physical_end || !valid_access(access))
        return false;
    Mapping direct;
    const bool mapped = pa < direct_capacity && query({direct_base + pa}, direct);
    if (cache == Cache::write_back)
        return mapped && direct.cache == cache &&
               (access == Access::read_only || direct.access == Access::read_write);
    FirmwareMemory firmware;
    if (boot_information().firmware_memory({pa, pa + page_size}, firmware) && firmware.write_back) {
        return false; // Live firmware aliases must retain their WB policy.
    }
    // Device pages have no RAM alias. Restrict to >=1 MiB; VGA has its own UC map.
    return cache == Cache::uncached && pa >= 0x100000 && !mapped && direct_flags(pa) != 0 &&
           !(pa >= reinterpret_cast<uintptr_t>(kernel_text_start) - kernel_base &&
             pa < reinterpret_cast<uintptr_t>(kernel_end) - kernel_base);
}

}

namespace kernel::x86 {

void initialize_page_attributes() {
    // Application processors start with their own IA32_PAT. At this point
    // Tunix tables use only indices 0 (WB) and 3 (UC). Install WC at the
    // as-yet-unused index 1 (PWT alone) before admitting any user mappings.
    // No live alias or translation has its type changed.
    constexpr uint32_t ia32_pat = 0x277;
    const auto pat = read_msr(ia32_pat);
    if ((pat & 0xff) != 6 || ((pat >> 24) & 0xff) != 0)
        debug::panic("paging", "incompatible CPU page attribute table");
    if (((pat >> 8) & 0xff) != 1)
        write_msr(ia32_pat, (pat & ~0xff00ull) | 0x100);
}

// Build a fresh CR3 while the bootstrap identity map is still available.
// Activate it only after kernel aliases, guards, and the direct map are ready.
bool initialize_paging(const memory::BootInfo& boot, memory::Range info) {
    using namespace memory;
    retained_info = info;
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000), "c"(0));
    if (a < 0x80000008)
        return false;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001), "c"(0));
    if (!(d & (1u << 20)))
        return false;
    const bool gigabyte = d & (1u << 26);
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000008), "c"(0));
    const unsigned width = a & 255;
    if (width < 32 || width > 52)
        return false;
    physical_end = 1ull << width;
    if (boot.ram_end() > direct_capacity || boot.ram_end() > physical_end)
        return false;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(d & (1u << 16)))
        return false;
    const auto pat = read_msr(0x277);
    if ((pat & 255) != 6 || ((pat >> 24) & 255) != 0)
        return false; // WB index 0, UC index 3.
    root_address = pages.allocate();
    if (!root_address)
        return false;
    zero_page(root_address);
    const auto fail = []() {
        destroy_tables(root_address);
        root_address = 0;
        return false;
    };
    const auto kernel_first = reinterpret_cast<uintptr_t>(kernel_text_start);
    const auto kernel_last = reinterpret_cast<uintptr_t>(kernel_end);
    for (auto va = kernel_first; va < kernel_last; va += page_size) {
        const auto flags = kernel_flags(va);
        if (flags && !insert(va, va - kernel_base, flags))
            return fail();
    }
    // Keep only the console page in the lower half; discard bootstrap identity RAM.
    if (!insert(0xb8000, 0xb8000, present | writable | nx | uncached))
        return fail();
    if (!insert(kernel_link_base + 0xb8000, 0xb8000, present | writable | nx | uncached))
        return fail(); // Supervisor VGA alias is present in every private root.
    for (size_t i = 0; i < boot.region_count(); ++i) {
        uint32_t type;
        const auto range = boot.region(i, type);
        if (type != 1 || range.begin == range.end)
            continue;
        auto pa = (range.begin + page_size - 1) & ~(page_size - 1);
        const auto end = range.end & ~(page_size - 1);
        while (pa < end) {
            unsigned shift = 12;
            // Large leaves are only used outside the kernel's mixed-permission area.
            for (unsigned candidate = 30; candidate >= 21; candidate -= 9) {
                const uint64_t span = 1ull << candidate;
                if ((candidate == 30 && !gigabyte) || (pa & (span - 1)) || span > end - pa || !pa)
                    continue;
                if (pa < kernel_last - kernel_base && pa + span > kernel_first - kernel_base)
                    continue;
                if (boot.usable({pa, pa + span})) {
                    shift = candidate;
                    break;
                }
            }
            const uint64_t span = 1ull << shift;
            const auto flags = direct_flags(pa);
            if (flags && boot.usable({pa, pa + span}) &&
                !build_mapping(direct_base + pa, pa, flags, shift))
                return fail();
            pa += span;
        }
    }
    // EFI loaders may mark the loaded ELF as reserved rather than usable RAM.
    // Its owned backing still needs the same protected, NX direct aliases.
    for (auto va = kernel_first; va < kernel_last; va += page_size) {
        const auto pa = va - kernel_base;
        const auto flags = direct_flags(pa);
        if (flags && !build_mapping(direct_base + pa, pa, flags, 12))
            return fail();
    }
    // The loader's block remains reserved and accessible even if its RAM type
    // is conservative. It was already validated within the bootstrap window.
    for (auto pa = info.begin & ~(page_size - 1); pa < info.end; pa += page_size)
        if (!build_mapping(direct_base + pa, pa, direct_flags(pa), 12))
            return fail();
    const auto& fb = boot.framebuffer();
    if (fb.type == 1 && fb.bytes) {
        const auto first = fb.address & ~(page_size - 1);
        if (fb.address >= physical_end || fb.bytes > physical_end - fb.address)
            return fail();
        for (auto pa = first; pa < fb.address + fb.bytes; pa += page_size) {
            if (!build_mapping(framebuffer_base + pa - first, pa,
                               present | writable | nx | uncached, 12))
                return fail();
        }
    }
    // Publish every dynamic kernel branch before any private root copies it.
    // Each managed arena owns one PDPT; lower PD/PT tables populate lazily and
    // may be reclaimed under that arena's lock after acknowledged shootdowns.
    static_assert(arena_pages * page_size == (1ull << 39));
    for (auto va = mapping_base; va < allocation_base + allocation_pages * page_size;
         va += 1ull << 39) {
        auto& entry = table(root_address)[(va >> 39) & 511];
        if (!entry) {
            const auto frame = pages.allocate();
            if (!frame)
                return fail();
            zero_page(frame);
            entry = frame | present | writable;
        }
    }
    write_msr(0xc0000080, read_msr(0xc0000080) | (1ull << 11));
    uint64_t cr0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    asm volatile("mov %0, %%cr0" : : "r"(cr0 | (1ull << 16)) : "memory");
    flush();
    active = true;
    initialize_page_attributes();
    initialize_pcid();
    return true;
}

bool paging_self_test() {
    using namespace memory;
    uint64_t cr0, cr3;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    Mapping mapping;
    if (cr3 != root_address || !(cr0 & (1ull << 16)) || !(read_msr(0xc0000080) & (1ull << 11)) ||
        query({0}, mapping) ||
        query({reinterpret_cast<uintptr_t>(kernel_text_start) - kernel_base}, mapping))
        return false;
    for (auto va = reinterpret_cast<uintptr_t>(kernel_text_start);
         va < reinterpret_cast<uintptr_t>(kernel_end); va += page_size) {
        const auto flags = kernel_flags(va);
        if (!flags) {
            if (query({va}, mapping) || query({direct_base + va - kernel_base}, mapping))
                return false;
        } else {
            if (!query({va}, mapping) || mapping.executable != !(flags & nx) ||
                (mapping.access == Access::read_write) != bool(flags & writable))
                return false;
            if (!query({direct_base + va - kernel_base}, mapping) || mapping.executable ||
                (mapping.access == Access::read_write) != bool(flags & writable))
                return false;
        }
    }
    const auto& fb = boot_information().framebuffer();
    if (fb.bytes && fb.type == 1) {
        const auto first = fb.address & ~(page_size - 1);
        for (auto pa = first; pa < fb.address + fb.bytes; pa += page_size) {
            if (!query({framebuffer_base + pa - first}, mapping) || mapping.physical.value != pa ||
                mapping.executable || mapping.access != Access::read_write ||
                mapping.cache != Cache::uncached ||
                (pa < direct_capacity && query({direct_base + pa}, mapping)))
                return false;
        }
    }
    return true;
}
}

namespace kernel::memory {
uint64_t kernel_root() {
    return root_address;
}

bool vm_transaction_active() {
    return batch().depth != 0;
}

bool query(VirtualAddress va, Mapping& result) {
    if (!allocation_context())
        return false;
    VmGuard transaction(domain_mask(va.value));
    if (!root_address || !canonical(va.value))
        return false;
    auto* entries = table(root_address);
    uint64_t value = 0;
    unsigned shift;
    for (shift = 39; shift >= 12; shift -= 9) {
        value = __atomic_load_n(&entries[(va.value >> shift) & 511], __ATOMIC_ACQUIRE);
        if (!(value & present))
            return false;
        if (shift == 12 || (shift != 39 && (value & huge)))
            break;
        entries = table(value & address_mask);
    }
    const uint64_t span = 1ull << shift;
    result = {{(value & address_mask) + (va.value & (span - 1))},
              size_t(span),
              (value & writable) ? Access::read_write : Access::read_only,
              (value & uncached) ? Cache::uncached : Cache::write_back,
              !(value & nx)};
    return true;
}

void* physical_pointer(PhysicalAddress pa) {
    Mapping result;
    if (pa.value >= direct_capacity || !query({direct_base + pa.value}, result))
        return nullptr;
    return reinterpret_cast<void*>(direct_base + pa.value);
}

bool map_page(VirtualAddress va, PhysicalAddress pa, Access access, Cache cache) {
    if (!allocation_context())
        return false;
    VmGuard transaction(domain_mask(va.value));
    if (!writable_context() || !dynamic_address(va.value) ||
        !borrowed_allowed(pa.value, access, cache))
        return false;
    return insert(va.value, pa.value,
                  present | nx | (access == Access::read_write ? writable : 0) |
                      (cache == Cache::uncached ? uncached : 0));
}

bool unmap_page(VirtualAddress va) {
    if (!allocation_context())
        return false;
    VmGuard transaction(domain_mask(va.value));
    return writable_context() && dynamic_address(va.value) && remove(va.value);
}

bool protect_page(VirtualAddress va, Access access) {
    if (!allocation_context())
        return false;
    VmGuard transaction(domain_mask(va.value));
    if (!writable_context() || !dynamic_address(va.value) || !valid_access(access))
        return false;
    unsigned shift;
    auto* entry = find(va.value, shift);
    if (!entry || shift != 12 ||
        !borrowed_allowed(*entry & address_mask, access,
                          (*entry & uncached) ? Cache::uncached : Cache::write_back))
        return false;
    // Clear dirty when removing write: RO+dirty is a CET shadow-stack encoding.
    if (access == Access::read_write)
        __atomic_fetch_or(entry, writable, __ATOMIC_RELAXED);
    else
        __atomic_fetch_and(entry, ~(writable | (1ull << 6)), __ATOMIC_RELAXED);
    invalidate(va.value);
    return true;
}

// The caller exclusively owns a fresh frame with no borrowed aliases. Splits
// are permanent: readers can walk old or new ancestors without reclamation races.
// Each 1-GiB physical domain serializes its possible huge-page split.
bool protect_shadow_backing(PhysicalAddress pa, bool protect) {
    if (!allocation_context() || !pa.value || pa.value % page_size || pa.value >= direct_capacity)
        return false;
    Mapping original;
    if (!query({direct_base + pa.value}, original) || original.physical.value != pa.value ||
        original.cache != Cache::write_back || original.executable)
        return false;
    uint64_t prepared[2]{};
    if (protect) {
        const unsigned first_split = original.page_bytes == (1ull << 30)   ? 0
                                     : original.page_bytes == (1ull << 21) ? 1
                                                                           : 2;
        for (unsigned i = first_split; i < 2; ++i) {
            auto& frame = prepared[i];
            frame = allocate_frame();
            if (!frame) {
                for (auto remaining : prepared)
                    if (remaining)
                        release_frame(remaining);
                return false;
            }
        }
    }
    bool ok = false;
    {
        VmGuard transaction(1ull << (legacy_domain + 1 + ((pa.value >> 30) % direct_domains)));
        const auto address = direct_base + pa.value;
        unsigned shift;
        auto* entry = find(address, shift);
        if (entry && !(*entry & uncached) && (*entry & nx)) {
            while (shift > 12 && protect) {
                const auto frame = prepared[shift == 30 ? 0 : 1];
                if (!frame)
                    break;
                prepared[shift == 30 ? 0 : 1] = 0;
                const auto original = *entry;
                const auto start = original & address_mask;
                const auto flags = original & ~address_mask & ~huge;
                auto* children = table(frame);
                for (unsigned i = 0; i < 512; ++i)
                    children[i] =
                        (start + (uint64_t(i) << (shift - 9))) | flags | (shift == 30 ? huge : 0);
                __atomic_store_n(entry, frame | present | writable, __ATOMIC_RELEASE);
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
                __atomic_add_fetch(&shadow_split_pages, 1ull, __ATOMIC_RELAXED);
#endif
                batch().full = true;
                entry = find(address, shift);
            }
            if (shift == 12 && (*entry & address_mask) == pa.value) {
                if (protect)
                    __atomic_fetch_and(entry, ~(writable | (1ull << 6)), __ATOMIC_RELEASE);
                else
                    __atomic_fetch_or(entry, writable, __ATOMIC_RELEASE);
                invalidate(address);
                ok = true;
            }
        }
    }
    for (auto frame : prepared)
        if (frame)
            release_frame(frame);
    return ok;
}

#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
uint64_t shadow_backing_table_pages() {
    return __atomic_load_n(&shadow_split_pages, __ATOMIC_RELAXED);
}
#endif

bool map_mmio(VirtualAddress va, PhysicalAddress pa, size_t count) {
    if (!allocation_context())
        return false;
    VmGuard transaction(
        domain_mask(va.value, count <= SIZE_MAX / page_size ? count * page_size : 0));
    if (!count || !dynamic_address(va.value) ||
        count > (device_mapping_base - va.value) / page_size || pa.value >= physical_end ||
        count > (physical_end - pa.value) / page_size)
        return false;
    size_t done = 0;
    for (; done < count; ++done)
        if (!map_page({va.value + done * page_size}, {pa.value + done * page_size},
                      Access::read_write, Cache::uncached))
            break;
    if (done == count)
        return true;
    while (done) {
        --done;
        unmap_page({va.value + done * page_size});
    }
    return false;
}

// Reserve device VA before installing leaves. Keep that reservation until
// rollback or unmap has invalidated every CPU's cached translation.
static DeviceMapping map_borrowed(PhysicalAddress pa, size_t count, bool firmware,
                                  FirmwareAccess access = FirmwareAccess::read_write) {
    constexpr auto end = mapping_end - page_size; // Private firmware scratch page.
    if (!allocation_context() || !count || pa.value % page_size ||
        count > (end - device_mapping_base) / page_size || pa.value >= physical_end ||
        count > (physical_end - pa.value) / page_size)
        return {};
    ExtentFrame metadata{take_frame()};
    if (!metadata.frame)
        return {};
    auto& extent = *new (physical_pointer({metadata.frame})) DeviceExtent{};
    VmGuard transaction(domain_mask(device_mapping_base));
    if (!writable_context())
        return {};
    const auto bytes = count * page_size;
    const auto base = device_extents.find_gap(device_mapping_base, end, bytes);
    if (!base)
        return {};
    extent.begin = base;
    extent.end = base + bytes;
    extent.metadata_frame = metadata.frame;
    if (!device_extents.insert(extent))
        kernel::debug::panic("mm", "overlapping device reservation");
    size_t done = 0;
    for (; done < count; ++done) {
        const auto physical = pa.value + done * page_size;
        auto flags = present | writable | nx | uncached;
        bool allowed = false;
        if (firmware) {
            const Range page{physical, physical + page_size};
            const Range kernel{reinterpret_cast<uintptr_t>(kernel_text_start) - kernel_base,
                               reinterpret_cast<uintptr_t>(kernel_end) - kernel_base};
            FirmwareMemory policy;
            Mapping alias;
            allowed = boot_information().firmware_memory(page, policy) &&
                      (policy.writable || access != FirmwareAccess::read_write) &&
                      !(page.begin < kernel.end && kernel.begin < page.end) &&
                      !(page.begin < retained_info.end && retained_info.begin < page.end) &&
                      !(physical < direct_capacity && query({direct_base + physical}, alias));
            if (policy.write_back) {
                flags &= ~uncached;
            }
            if (!policy.writable || access == FirmwareAccess::read_only) {
                flags &= ~writable;
            }
        } else {
            const auto device_access =
                access == FirmwareAccess::read_only ? Access::read_only : Access::read_write;
            allowed = borrowed_allowed(physical, device_access, Cache::uncached);
            if (device_access == Access::read_only)
                flags &= ~writable;
        }
        if (!allowed ||
            !insert(base + done * page_size, physical,
                    flags | owned | (done == 0 ? first : 0) | (done + 1 == count ? last : 0)))
            break;
    }
    if (done == count) {
        extent.published = true;
        metadata.frame = 0; // The registry owns it until unmap completes.
        return {reinterpret_cast<void*>(base), count};
    }
    while (done)
        remove(base + --done * page_size);
    sync_batch();
    if (device_extents.remove(base) != &extent)
        kernel::debug::panic("mm", "lost incomplete device reservation");
    return {};
}

DeviceMapping map_device(PhysicalAddress pa, size_t count, Access access) {
    return map_borrowed(pa, count, false,
                        access == Access::read_only ? FirmwareAccess::read_only
                                                    : FirmwareAccess::read_write);
}

DeviceMapping map_firmware(PhysicalAddress pa, size_t count, FirmwareAccess access) {
    return map_borrowed(pa, count, true, access);
}

bool unmap_device(DeviceMapping mapping) {
    if (!allocation_context())
        return false;
    VmGuard transaction(domain_mask(device_mapping_base));
    constexpr auto end = mapping_end - page_size;
    const auto base = reinterpret_cast<uintptr_t>(mapping.base);
    if (!writable_context() || base < device_mapping_base || base >= end || base % page_size ||
        !mapping.count || mapping.count > (end - base) / page_size)
        return false;
    auto* extent = static_cast<DeviceExtent*>(device_extents.find(base));
    if (!extent || extent->begin != base || extent->end != base + mapping.count * page_size ||
        !extent->published)
        return false;
    for (size_t i = 0; i < mapping.count; ++i) {
        unsigned shift;
        const auto* entry = find(base + i * page_size, shift);
        if (!entry || shift != 12 || !(*entry & owned) || bool(*entry & first) != (i == 0) ||
            bool(*entry & last) != (i + 1 == mapping.count))
            return false;
    }
    extent->published = false; // Exclude duplicate retirement across lock drops.
    for (size_t i = 0; i < mapping.count; ++i)
        remove(base + i * page_size);
    sync_batch();
    if (device_extents.remove(base) != extent)
        kernel::debug::panic("mm", "lost device reservation");
    const auto metadata = extent->metadata_frame;
    transaction.outside([&]() { release_frame(metadata); });
    return true;
}

// Copy through a private read-only scratch page instead of publishing a
// firmware pointer. The caller receives ordinary bytes with bounded lifetime.
bool copy_firmware(const BootInfo& boot, PhysicalAddress pa, void* output, size_t bytes) {
    if (!allocation_context())
        return false;
    VmGuard transaction(domain_mask(device_mapping_base));
    constexpr uintptr_t scratch = mapping_end - page_size;
    if (!writable_context() || !output || !bytes || bytes > page_size || pa.value >= physical_end ||
        bytes > physical_end - pa.value)
        return false;
    // Validate all pages before reading any bytes. Firmware in usable RAM is
    // rejected: it would need reservation before the physical allocator starts.
    const auto first_page = pa.value & ~(page_size - 1);
    const auto end = pa.value + bytes;
    for (auto page = first_page; page < end; page += page_size) {
        if (!boot.firmware({page, page + page_size}))
            return false;
    }
    auto* destination = static_cast<uint8_t*>(output);
    while (bytes) {
        const auto page = pa.value & ~(page_size - 1);
        const auto offset = pa.value - page;
        const size_t count = bytes < page_size - offset ? bytes : page_size - offset;
        Mapping alias;
        uint64_t flags = present | nx | uncached;
        FirmwareMemory policy;
        if (boot.firmware_memory({page, page + page_size}, policy) && policy.write_back) {
            flags &= ~uncached;
        }
        if (page < direct_capacity && query({direct_base + page}, alias)) {
            flags = alias.cache == Cache::write_back ? flags & ~uncached : flags | uncached;
        }
        if (!insert(scratch, page, flags))
            return false;
        const auto* source = reinterpret_cast<const volatile uint8_t*>(scratch + offset);
        for (size_t i = 0; i < count; ++i)
            destination[i] = source[i];
        remove(scratch);
        destination += count;
        pa.value += count;
        bytes -= count;
    }
    return true;
}

// Reserve the complete VA extent before preparing backing in bounded chunks.
// The reservation survives lock drops, migration, partial insertion, and rollback.
static PageAllocation allocate_region(size_t count, bool guard, size_t begin_page, size_t end_page,
                                      bool& reserved) {
    if (!allocation_context())
        return {};
    if (!count || count > allocation_pages - size_t(guard))
        return {};
    const auto total = count + size_t(guard);
    if (total > end_page - begin_page)
        return {};
    ExtentFrame metadata{take_frame()};
    if (!metadata.frame) {
        reserved = true; // Physical failure: do not retry every VA arena.
        return {};
    }
    auto* extent = new (physical_pointer({metadata.frame})) Extent;
    VmGuard transaction(
        domain_mask(allocation_base + begin_page * page_size, (end_page - begin_page) * page_size));
    if (!writable_context())
        return {};
    const auto first_arena = begin_page / arena_pages;
    const auto last_arena = (end_page - 1) / arena_pages;
    auto& hint = domains[mapping_domains + first_arena].hint;
    const auto end = allocation_base + end_page * page_size;
    uintptr_t address = 0;
    for (unsigned pass = 0; pass < 2 && !address; ++pass) {
        auto begin =
            allocation_base +
            (pass || hint < begin_page || hint >= end_page ? begin_page : hint) * page_size;
        if (first_arena == last_arena) {
            address = reservations[first_arena].find_gap(begin, end, total * page_size);
            continue;
        }
        // Unusual cross-arena extents: bounded searches between checkpoints.
        // After every lock drop, recheck the entire proposed interval.
        unsigned examined = 0;
        while (begin < end && total * page_size <= end - begin) {
            auto next = begin;
            for (size_t arena = first_arena; arena <= last_arena; ++arena)
                if (auto* overlap =
                        reservations[arena].first_overlap(begin, begin + total * page_size))
                    if (overlap->end > next)
                        next = overlap->end;
            if (next == begin) {
                address = begin;
                break;
            }
            begin = next;
            if (++examined == 32) {
                sync_batch();
                examined = 0;
            }
        }
    }
    if (!address)
        return {};
    const auto start = (address - allocation_base) / page_size;
    const auto finish = address + total * page_size;
    for (size_t arena = start / arena_pages; arena <= (start + total - 1) / arena_pages; ++arena) {
        auto& node = extent->ranges[arena];
        const auto low = allocation_base + arena * arena_pages * page_size;
        const auto high = low + arena_pages * page_size;
        node.begin = address > low ? address : low;
        node.end = finish < high ? finish : high;
        node.offset = metadata.frame;
        if (!reservations[arena].insert(node))
            kernel::debug::panic("mm", "overlapping managed reservation");
    }
    reserved = true;
    auto& stats = managed_stats[start / arena_pages];
    stats.reserved_pages += total;
    ++stats.metadata_pages;
    if (stats.reserved_pages > stats.arena_peak_pages)
        stats.arena_peak_pages = stats.reserved_pages;
    const auto base = allocation_base + (start + size_t(guard)) * page_size;
    size_t done = 0;
    while (done < count) {
        uint64_t prepared[32];
        size_t available = 0;
        const auto wanted = count - done < 32 ? count - done : 32;
        transaction.outside([&]() {
            for (; available < wanted; ++available) {
                const auto frame = take_frame();
                if (!frame)
                    break;
                zero_page(frame);
                prepared[available] = frame;
            }
        });
        size_t used = 0;
        for (; used < available; ++used, ++done) {
            const auto flags = present | writable | nx | owned | (done == 0 ? first : 0) |
                               (done + 1 == count ? last : 0) | (guard ? guarded : 0);
            if (!insert(base + done * page_size, prepared[used], flags))
                break;
        }
        if (used != available || available != wanted) {
            transaction.outside([&]() {
                for (; used < available; ++used)
                    release_frame(prepared[used]);
            });
            break;
        }
    }
    if (done != count) {
        while (done) {
            --done;
            unsigned shift;
            const auto frame = *find(base + done * page_size, shift) & address_mask;
            remove(base + done * page_size);
            retire_frame(frame);
        }
        sync_batch();
        for (size_t arena = start / arena_pages; arena <= (start + total - 1) / arena_pages;
             ++arena)
            reservations[arena].remove(extent->ranges[arena].begin);
        stats.reserved_pages -= total;
        --stats.metadata_pages;
        return {};
    }
    hint = start + total;
    stats.backing_pages += count;
    metadata.frame = 0; // Reservation owns metadata through acknowledged retirement.
    return {reinterpret_cast<void*>(base), count, guard};
}

ManagedUsage managed_usage() {
    ManagedUsage result;
    for (size_t arena = 0; arena < allocation_domains; ++arena) {
        VmGuard transaction(1ull << (mapping_domains + arena));
        const auto& stats = managed_stats[arena];
        result.reserved_pages += stats.reserved_pages;
        result.backing_pages += stats.backing_pages;
        result.metadata_pages += stats.metadata_pages;
        result.arena_peak_pages += stats.arena_peak_pages;
    }
    return result;
}

// Try a CPU-preferred arena first. Once VA was reserved, failure is physical
// OOM and retrying other arenas would not recover memory.
PageAllocation allocate_pages(size_t count, bool guard) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::page_alloc,
                                           count * 4096);
    if (!allocation_context() || !count || count > allocation_pages - size_t(guard))
        return {};
    MemoryPin pin;
    const auto preferred = kernel::x86::current_cpu().id.value % allocation_domains;
    if (count + size_t(guard) <= arena_pages) {
        for (size_t n = 0; n < allocation_domains; ++n) {
            const auto arena = (preferred + n) % allocation_domains;
            bool reserved = false;
            const auto result = allocate_region(count, guard, arena * arena_pages,
                                                (arena + 1) * arena_pages, reserved);
            if (reserved)
                return result; // Physical OOM is independent of the VA arena.
        }
    }
    // Preserve large contiguous VA extents, including runs spanning arenas.
    bool reserved = false;
    return allocate_region(count, guard, 0, allocation_pages, reserved);
}

// Caller owns this unpublished allocation. Initialize tokens before sealing;
// afterwards only architectural shadow-stack stores may update its contents.
bool seal_shadow_pages(PageAllocation allocation) {
    if (!allocation.base || !allocation.count)
        return false;
    const auto base = reinterpret_cast<uintptr_t>(allocation.base);
    size_t done = 0;
    for (; done < allocation.count; ++done) {
        Mapping mapping;
        if (!query({base + done * page_size}, mapping) ||
            !protect_shadow_backing(mapping.physical, true))
            break;
    }
    if (done != allocation.count) {
        while (done) {
            Mapping mapping;
            query({base + --done * page_size}, mapping);
            if (!protect_shadow_backing(mapping.physical, false))
                kernel::debug::panic("cet", "shadow rollback failed");
        }
        return false;
    }
    VmGuard transaction(domain_mask(base, allocation.count * page_size));
    for (size_t i = 0; i < allocation.count; ++i) {
        unsigned shift;
        auto* entry = find(base + i * page_size, shift);
        if (!entry || shift != 12 || !(*entry & owned))
            kernel::debug::panic("cet", "invalid owned shadow allocation");
        __atomic_store_n(entry, (*entry & ~writable) | (1ull << 6), __ATOMIC_RELEASE);
        invalidate(base + i * page_size);
    }
    return true;
}

bool free_shadow_pages(PageAllocation allocation) {
    const auto base = reinterpret_cast<uintptr_t>(allocation.base);
    for (size_t i = 0; i < allocation.count; ++i) {
        Mapping mapping;
        if (!query({base + i * page_size}, mapping) ||
            !protect_shadow_backing(mapping.physical, false))
            return false;
    }
    return free_pages(allocation);
}

// Validate the entire owned extent before removing any mapping. Do not
// release its VA reservation until table/frame retirement is acknowledged.
bool free_pages(PageAllocation allocation) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::page_free,
                                           allocation.count * 4096);
    if (!allocation_context())
        return false;
    const auto base = reinterpret_cast<uintptr_t>(allocation.base);
    if (base < allocation_base || base % page_size || !allocation.count ||
        base >= allocation_base + allocation_pages * page_size ||
        allocation.count > (allocation_base + allocation_pages * page_size - base) / page_size ||
        (allocation.guarded && base == allocation_base))
        return false;
    VmGuard transaction(domain_mask(base - size_t(allocation.guarded) * page_size,
                                    (allocation.count + size_t(allocation.guarded)) * page_size));
    if (!writable_context())
        return false;
    const auto start = (base - allocation_base) / page_size;
    const auto reservation_start = start - size_t(allocation.guarded);
    auto* reservation = reservations[reservation_start / arena_pages].find(
        allocation_base + reservation_start * page_size);
    if (!reservation || reservation->begin != allocation_base + reservation_start * page_size)
        return false;
    const auto metadata_frame = reservation->offset;
    auto* extent = static_cast<Extent*>(physical_pointer({metadata_frame}));
    for (size_t i = 0; i < allocation.count; ++i) {
        unsigned shift;
        const auto* entry = find(base + i * page_size, shift);
        if (!entry || shift != 12 || !(*entry & owned) || bool(*entry & first) != (i == 0) ||
            bool(*entry & last) != (i + 1 == allocation.count) ||
            bool(*entry & guarded) != allocation.guarded)
            return false;
        // No entry pointer survives the boundary. The caller-owned extent
        // stays reserved while peers and the scheduler make progress.
        if ((i & 31) == 31)
            sync_batch();
    }
    for (size_t i = 0; i < allocation.count; ++i) {
        unsigned shift;
        const auto frame = *find(base + i * page_size, shift) & address_mask;
        remove(base + i * page_size);
        retire_frame(frame);
    }
    sync_batch();
    for (size_t arena = reservation_start / arena_pages;
         arena <= (start + allocation.count - 1) / arena_pages; ++arena)
        if (reservations[arena].remove(extent->ranges[arena].begin) != &extent->ranges[arena])
            kernel::debug::panic("mm", "lost managed reservation");
    domains[mapping_domains + reservation_start / arena_pages].hint = reservation_start;
    auto& stats = managed_stats[reservation_start / arena_pages];
    stats.reserved_pages -= allocation.count + size_t(allocation.guarded);
    stats.backing_pages -= allocation.count;
    --stats.metadata_pages;
    transaction.outside([&]() { release_frame(metadata_frame); });
    return true;
}
}

namespace kernel::memory {
#if TUNIX_SELF_TESTS
bool paging_failure_self_test() {
    drain_frame_caches();
    const auto before = pages.free_pages();
    constexpr size_t budgets[] = {0, 1, 2, 3, 4, 35, 70, 150};
    for (const size_t budget : budgets) {
        frame_budget = budget;
        const auto allocation = allocate_pages(budget + 64, true);
        frame_budget = SIZE_MAX;
        drain_frame_caches();
        if (allocation.base || pages.free_pages() != before)
            return false;
    }
    // Small extents deliberately straddle both PT and arena boundaries. Failed
    // preparation must unwind either side without losing the VA reservation.
    constexpr size_t boundaries[] = {512, arena_pages};
    for (const size_t boundary : boundaries) {
        for (size_t budget = 0; budget < 9; ++budget) {
            frame_budget = budget;
            bool reserved = false;
            const auto allocation = allocate_region(4, false, boundary - 2, boundary + 2, reserved);
            frame_budget = SIZE_MAX;
            if (!reserved || (allocation.base && !free_pages(allocation)))
                return false;
            drain_frame_caches();
            if (pages.free_pages() != before)
                return false;
        }
    }
    if (!physical_pointer({0xfee00000})) {
        for (size_t budget = 0; budget < 2; ++budget) {
            frame_budget = budget;
            const auto mapping = map_device({0xfee00000}, 2);
            frame_budget = SIZE_MAX;
            drain_frame_caches();
            if (mapping.base || pages.free_pages() != before)
                return false;
        }
    }
    return true;
}
#endif
}

extern "C" char ap_trampoline_start[], ap_trampoline_end[];
extern "C" char ap_trampoline_gdt[], ap_trampoline_gdtr[];
extern "C" char ap_trampoline_target[], ap_trampoline_long[];

namespace kernel::x86 {

// APs start in a validated low page and need a low-address CR3 before long mode.
// The temporary root shares runtime tables but adds the trampoline identity leaf.
uint64_t prepare_ap_trampoline() {
    using namespace memory;
    ap_address =
        boot_information().ap_page({reinterpret_cast<uintptr_t>(kernel_text_start) - kernel_base,
                                    reinterpret_cast<uintptr_t>(kernel_end) - kernel_base},
                                   retained_info);
    if (!ap_address)
        return 0;
    VmGuard transaction(domain_mask(ap_address));
    const Range low{ap_address, ap_address + page_size};
    if (!writable_context() || !boot_information().usable(low) ||
        boot_information().overlaps_module(low) ||
        (retained_info.begin < low.end && low.begin < retained_info.end))
        return 0;
    auto* destination = static_cast<uint8_t*>(physical_pointer({low.begin}));
    const auto bytes = size_t(ap_trampoline_end - ap_trampoline_start);
    if (!destination || bytes >= 0xe00)
        return 0;
    for (size_t i = 0; i < bytes; ++i)
        destination[i] = ap_trampoline_start[i];
    const auto patch = [&](size_t offset, uint32_t value) {
        for (unsigned byte = 0; byte < 4; ++byte)
            destination[offset + byte] = uint8_t(value >> (byte * 8));
    };
    patch(ap_trampoline_gdtr - ap_trampoline_start + 2,
          uint32_t(ap_address + (ap_trampoline_gdt - ap_trampoline_start)));
    patch(ap_trampoline_target - ap_trampoline_start,
          uint32_t(ap_address + (ap_trampoline_long - ap_trampoline_start)));
    if (!insert(low.begin, low.begin, present))
        return 0;
    const auto root = pages.allocate(1, 1, 0x100000, 1ull << 32);
    if (!root) {
        remove(low.begin);
        return 0;
    }
    auto* target = table(root);
    const auto* source = table(root_address);
    for (size_t i = 0; i < 512; ++i)
        target[i] = source[i];
    return root;
}

uint64_t ap_trampoline_address() {
    return ap_address;
}

// All APs now use the runtime CR3. Remove low executable access and retire
// the temporary root only after a broadcast invalidation completes.
void finish_ap_trampoline(uint64_t temporary_root) {
    VmGuard transaction(domain_mask(ap_address));
    remove(ap_address);
    retire_frame(temporary_root);
}
}
