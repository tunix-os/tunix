// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <semaphore.h>
#include <stdarg.h>
#include <stdlib.h>
#include "wait_internal.hpp"
#include "thread_internal.hpp"

namespace {
tunix::sync::Lock registry_lock;

struct Entry {
    Entry* next;
    uint64_t identity;
    sem_t* semaphore;
    unsigned references;
};

Entry* entries;

struct Guard {
    Guard() {
        registry_lock.lock();
    }

    ~Guard() {
        registry_lock.unlock();
    }
};

sem_t* failure(int error) {
    errno = error;
    return SEM_FAILED;
}
}

extern "C" void __tunix_named_prefork() {
    registry_lock.lock();
}

extern "C" void __tunix_named_postfork(long result) {
    if (!result)
        __atomic_store_n(&registry_lock.state, 0, __ATOMIC_RELEASE);
    else
        registry_lock.unlock();
}

extern "C" sem_t* sem_open(const char* name, int flags, ...) {
    tunix::thread::DeferCancellation defer;
    if (flags & ~(O_CREAT | O_EXCL))
        return failure(EINVAL);
    unsigned mode = 0, value = 0;
    if (flags & O_CREAT) {
        va_list arguments;
        va_start(arguments, flags);
        mode = va_arg(arguments, unsigned);
        value = va_arg(arguments, unsigned);
        va_end(arguments);
    }
    // Serialize cache insertion and lifetime through fork. Kernel names can be
    // unlinked/recreated concurrently, so cache by object identity, never name.
    Guard guard;
    const auto fd =
        tunix_syscall6(TU_NAMED_MEMORY_OPEN, uintptr_t(name), unsigned(flags), mode, 1, value, 0);
    if (fd < 0)
        return failure(int(-fd));
    struct stat status;
    if (fstat(int(fd), &status)) {
        const int error = errno;
        close(int(fd));
        return failure(error);
    }
    for (auto* entry = entries; entry; entry = entry->next) {
        if (entry->identity == status.st_ino) {
            close(int(fd));
            if (entry->references == UINT32_MAX)
                return failure(EMFILE);
            ++entry->references;
            return entry->semaphore;
        }
    }
    auto* entry = static_cast<Entry*>(malloc(sizeof(Entry)));
    if (!entry) {
        close(int(fd));
        return failure(ENOMEM);
    }
    auto* mapping = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, int(fd), 0);
    const int error = errno;
    close(int(fd));
    if (mapping == MAP_FAILED) {
        free(entry);
        return failure(error);
    }
    *entry = {entries, status.st_ino, static_cast<sem_t*>(mapping), 1};
    entries = entry;
    return entry->semaphore;
}

extern "C" int sem_close(sem_t* semaphore) {
    Guard guard;
    for (auto** link = &entries; *link; link = &(*link)->next) {
        auto& entry = **link;
        if (entry.semaphore != semaphore)
            continue;
        if (entry.references > 1) {
            --entry.references;
            return 0;
        }
        if (munmap(semaphore, 4096))
            return -1;
        *link = entry.next;
        free(&entry);
        return 0;
    }
    errno = EINVAL;
    return -1;
}

extern "C" int sem_unlink(const char* name) {
    const auto result = tunix_syscall6(TU_NAMED_MEMORY_UNLINK, uintptr_t(name), 1, 0, 0, 0, 0);
    if (result < 0) {
        errno = int(-result);
        return -1;
    }
    return 0;
}
