#pragma once
#include <kernel/virtual_memory.hpp>
#include <kernel/wait.hpp>
#include <kernel/user_regions.hpp>

namespace kernel::user {
constexpr uintptr_t bottom = 0x10000;
constexpr uintptr_t top = 0x00007ffffffff000ull;
constexpr uintptr_t stack_top = top - 4096;

enum Permission : unsigned { read = 1, write = 2, execute = 4 };

// The sleeping lock serializes complete VM transactions, including preparation
// and acknowledged invalidation. IRQ/IPI handlers never acquire this lock.
struct Space {
    thread::Mutex mutex;
    RegionIndex regions;
    uint64_t generation = 0; // Incremented on successful topology/permission edits.
    uint64_t root = 0;
    unsigned references = 1;
    uintptr_t hint = 0x10000000;
    size_t page_count = 0;
    uint32_t active_cpus = 0;
};

bool valid_range(uintptr_t address, size_t bytes);
Space* create_space();
Space* fork_space(Space& parent);
void retain_space(Space& space);
void release_space(Space& space); // Last reference requires all CPUs off this root.
bool map(Space& space, uintptr_t address, size_t bytes, unsigned permissions);
uintptr_t map_anonymous(Space& space, uintptr_t hint, size_t bytes, unsigned permissions);
bool unmap(Space& space, uintptr_t address, size_t bytes);
bool protect(Space& space, uintptr_t address, size_t bytes, unsigned permissions);
bool copy_from(Space& space, void* output, uintptr_t address, size_t bytes);
bool copy_to(Space& space, uintptr_t address, const void* input, size_t bytes);
bool resolve_cow(Space& space, uintptr_t address);
bool executable(Space& space, uintptr_t address);
bool load_word(Space& space, uintptr_t address, uint32_t& value);
bool memory_self_test();            // Bootstrap maintenance thread, before user tasks exist.
void prepare_entry(Space& space);   // IF clear, publish before the CR3 load.
void finish_leave();                // IF clear, called after the idle/kernel CR3 has loaded.
void replace_current(Space& space); // IF clear, load a replacement root during exec.
}
