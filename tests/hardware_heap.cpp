#include <kernel/heap.hpp>
#include <cstdlib>
#include <cstring>
#include <cstdint>

// Exercise production alignment and overflow contracts under host sanitizers.
namespace kernel::memory {
void* allocate(size_t bytes, size_t alignment) {
    void* p = nullptr;
    if (alignment < sizeof(void*))
        alignment = sizeof(void*);
    return bytes && !posix_memalign(&p, alignment, bytes) ? p : nullptr;
}
void* allocate_zeroed(size_t count, size_t bytes, size_t alignment) {
    if (!bytes || count > SIZE_MAX / bytes)
        return nullptr;
    auto* p = allocate(count * bytes, alignment);
    return p ? std::memset(p, 0, count * bytes) : nullptr;
}
bool deallocate(void* pointer) {
    std::free(pointer);
    return true;
}
}
