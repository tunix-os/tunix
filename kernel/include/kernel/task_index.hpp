#pragma once
#include <kernel/id_index.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::user {
struct IndexMemory {
    using Lock = SpinLock;
    using Guard = LockedIrq;
    static void* allocate(size_t bytes, size_t alignment);
    static void deallocate(void* pointer);
};
#if TUNIX_SELF_TESTS
bool id_index_self_test();
#endif
}
