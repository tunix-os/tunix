#pragma once
#include <kernel/virtual_memory.hpp>
#include <kernel/wait.hpp>
#include <kernel/user_regions.hpp>

namespace kernel::user {
constexpr uintptr_t bottom = 0x10000;
constexpr uintptr_t top = 0x00007ffffffff000ull;
constexpr uintptr_t stack_top = top - 4096;

enum Permission : unsigned { read = 1, write = 2, execute = 4 };

// Topology writers exclude faults/copies; shared leases pin regions and ancestors.
// Within a shared lease, acquire at most one page domain, through copy/shootdown.
// IRQ/IPI handlers never acquire this lock.
struct Space {
    thread::RwLock topology;
    static constexpr unsigned domain_count = 32;

    struct alignas(64) PageDomain {
        thread::Mutex mutex;
    };

    PageDomain domains[domain_count];
    RegionIndex regions;
    uint64_t generation = 0; // Incremented on successful topology/permission edits.
    uint64_t root = 0;
    uint64_t user_root = 0; // Shared lower tables, private restricted supervisor tables.
    unsigned references = 1;
    uintptr_t hint = 0x10000000;
    size_t page_count = 0;
    uint32_t active_cpus = 0;
    uintptr_t image_entry = 0, image_phdr = 0, image_base = 0, interpreter_base = 0;
    unsigned image_phnum = 0;
    uintptr_t initial_shadow = 0;
    uintptr_t tls_layout = 0;
};

bool valid_range(uintptr_t address, size_t bytes);
Space* create_space();
Space* fork_space(Space& parent);
void retain_space(Space& space);
void release_space(Space& space); // Last reference requires all CPUs off this root.
uint64_t layout_random();         // Fast non-cryptographic layout entropy; no security guarantee.
// File bytes must belong to a permanent immutable image (currently embedded VFS).
bool map_image(Space& space, uintptr_t address, size_t bytes, unsigned permissions,
               const uint8_t* data, size_t file_bytes, size_t page_offset);
bool map(Space& space, uintptr_t address, size_t bytes, unsigned permissions);
uintptr_t map_anonymous(Space& space, uintptr_t hint, size_t bytes, unsigned permissions);
constexpr size_t shadow_stack_bytes = 64 * 1024;
constexpr size_t shadow_reservation_bytes = shadow_stack_bytes + 8192;
// Returns the reserved range start; both end pages are guards. SSP starts at
// base + 4096 + shadow_stack_bytes. Ordinary mmap/protect/copyout cannot mutate it.
uintptr_t map_shadow_stack(Space& space);
bool release_shadow_stack(Space& space, uintptr_t base);
bool write_shadow_stack(Space& space, uintptr_t address, uint64_t value);

// Caller owns a live task's shadow reservation. Only that task's exec/retirement
// can replace/release it; ordinary unmap/protect cannot. No VM lock on return.
constexpr bool valid_shadow_stack(uintptr_t base, uintptr_t ssp) {
    return base >= bottom && base <= top - shadow_reservation_bytes && !(ssp & 7) &&
           ssp >= base + 4096 && ssp <= base + 4096 + shadow_stack_bytes;
}

bool unmap(Space& space, uintptr_t address, size_t bytes);
bool protect(Space& space, uintptr_t address, size_t bytes, unsigned permissions);
bool copy_from(Space& space, void* output, uintptr_t address, size_t bytes);
bool copy_to(Space& space, uintptr_t address, const void* input, size_t bytes);
bool resolve_fault(Space& space, uintptr_t address, uint64_t error);
bool executable(Space& space, uintptr_t address);
bool load_word(Space& space, uintptr_t address, uint32_t& value);
// Process-context atomic release store, with topology/page leases and COW.
// Requires four-byte alignment; never writes through a shadow-stack alias.
bool store_word(Space& space, uintptr_t address, uint32_t value);
bool memory_self_test();            // Bootstrap maintenance thread, before user tasks exist.
void prepare_entry(Space& space);   // IF clear, publish before the CR3 load.
void finish_leave();                // IF clear, called after the idle/kernel CR3 has loaded.
void replace_current(Space& space); // IF clear, load a replacement root during exec.
}
