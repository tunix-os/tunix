#pragma once
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

/* Native adapter; the allocation algorithms and metadata layout are musl's. */
#define size_classes __tunix_malloc_size_classes
#define ctx __tunix_malloc_context
#define alloc_meta __tunix_malloc_alloc_meta
#define is_allzero __tunix_malloc_allzerop
#define malloc __tunix_malloc_impl
#define realloc __tunix_realloc_impl
#define free __tunix_free_impl
#define aligned_alloc __tunix_aligned_alloc_impl
/* Keep metadata, size-class groups and direct allocations on the same
 * independently randomized cursor without a syscall on the malloc fast path. */
#define mmap(a, n, p, f, d, o) mmap(a, n, p, (f) | TU_MAP_HEAP, d, o)
#define PAGESIZE 4096
#define MT 1
#define RDLOCK_IS_EXCLUSIVE 1
#define DISABLE_ALIGNED_ALLOC 0

void* __tunix_malloc_impl(size_t);
void* __tunix_realloc_impl(void*, size_t);
void __tunix_free_impl(void*);
void* __tunix_aligned_alloc_impl(size_t, size_t);
void __tunix_malloc_lock(void);
void __tunix_malloc_unlock(void);
uint64_t __tunix_malloc_secret(void);

#define LOCK_OBJ_DEF /* Lock storage and fork recovery belong to the native adapter. */
#define assert(x)                                                                                  \
    do {                                                                                           \
        if (!(x))                                                                                  \
            __builtin_trap();                                                                      \
    } while (0)
#define a_crash() __builtin_trap()

static inline int a_cas(volatile int* p, int expected, int value) {
    __atomic_compare_exchange_n(p, &expected, value, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

static inline void a_or(volatile int* p, int value) {
    __atomic_fetch_or(p, value, __ATOMIC_SEQ_CST);
}

static inline int a_ctz_32(uint32_t value) {
    return __builtin_ctz(value);
}

static inline int a_clz_32(uint32_t value) {
    return __builtin_clz(value);
}

static inline uint64_t get_random_secret(void) {
    return __tunix_malloc_secret();
}

static inline void rdlock(void) {
    __tunix_malloc_lock();
}

static inline void wrlock(void) {
    __tunix_malloc_lock();
}

static inline void unlock(void) {
    __tunix_malloc_unlock();
}

static inline void upgradelock(void) {}
