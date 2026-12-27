// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/random.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include "wait_internal.hpp"

extern "C" {
int __tunix_malloc_allzerop(void*);
void* __tunix_malloc_impl(size_t);
void* __tunix_realloc_impl(void*, size_t);
void __tunix_free_impl(void*);
void* __tunix_aligned_alloc_impl(size_t, size_t);
}

namespace {
tunix::sync::Lock allocation_lock;

bool multiply(size_t count, size_t size, size_t& result) {
    if (__builtin_mul_overflow(count, size, &result)) {
        errno = ENOMEM;
        return false;
    }
    return true;
}
}

extern "C" void __tunix_malloc_lock() {
    allocation_lock.lock();
}

extern "C" void __tunix_malloc_unlock() {
    allocation_lock.unlock();
}

extern "C" void __tunix_malloc_prefork() {
    allocation_lock.lock();
}

extern "C" void __tunix_malloc_postfork(long result) {
    if (!result) {
        // Other owners/waiters vanished. The child owns a private COW lock word.
        __atomic_store_n(&allocation_lock.state, 0, __ATOMIC_RELEASE);
    } else {
        allocation_lock.unlock();
    }
}

extern "C" uint64_t __tunix_malloc_secret() {
    uint64_t value;
    // The random syscall needs no allocator or userspace cache/lock.
    if (getentropy(&value, sizeof(value)))
        abort();
    return value;
}

extern "C" void* malloc(size_t size) {
    return __tunix_malloc_impl(size);
}

extern "C" void free(void* pointer) {
    const int saved = errno;
    __tunix_free_impl(pointer);
    errno = saved;
}

extern "C" void* calloc(size_t count, size_t size) {
    size_t bytes;
    if (!multiply(count, size, bytes)) {
        return nullptr;
    }
    void* pointer = __tunix_malloc_impl(bytes);
    // Fresh anonymous mappings already provide demand-zero pages.
    if (pointer && !__tunix_malloc_allzerop(pointer)) {
        memset(pointer, 0, bytes);
    }
    return pointer;
}

extern "C" void* realloc(void* pointer, size_t size) {
    // Native POSIX-oriented policy: zero size releases the old allocation.
    if (!size) {
        free(pointer);
        return nullptr;
    }
    return __tunix_realloc_impl(pointer, size);
}

extern "C" void* reallocarray(void* pointer, size_t count, size_t size) {
    size_t bytes;
    return multiply(count, size, bytes) ? realloc(pointer, bytes) : nullptr;
}

extern "C" void* aligned_alloc(size_t alignment, size_t size) {
    if (size & (alignment - 1)) {
        errno = EINVAL;
        return nullptr;
    }
    return memalign(alignment, size);
}

extern "C" void* memalign(size_t alignment, size_t size) {
    if (!alignment || (alignment & (alignment - 1))) {
        errno = EINVAL;
        return nullptr;
    }
    return __tunix_aligned_alloc_impl(alignment, size);
}

extern "C" int posix_memalign(void** result, size_t alignment, size_t size) {
    if (alignment < sizeof(void*) || (alignment & (alignment - 1))) {
        return EINVAL;
    }
    const int saved = errno;
    void* pointer = __tunix_aligned_alloc_impl(alignment, size);
    const int error = pointer ? 0 : errno;
    errno = saved;
    if (pointer) {
        *result = pointer;
    }
    return error;
}

extern "C" char* strndup(const char* source, size_t maximum) {
    const size_t length = strnlen(source, maximum);
    if (length == SIZE_MAX) {
        errno = ENOMEM;
        return nullptr;
    }
    auto* copy = static_cast<char*>(malloc(length + 1));
    if (copy) {
        memcpy(copy, source, length);
        copy[length] = 0;
    }
    return copy;
}

extern "C" char* strdup(const char* source) {
    return strndup(source, SIZE_MAX);
}
