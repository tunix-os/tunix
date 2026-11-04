#include <tunix.h>

struct tunix_directory {
    int fd;
    struct dirent entry;
};

extern "C" DIR* opendir(const char* name) {
    const auto fd = open(name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return nullptr;
    auto* directory = static_cast<DIR*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (directory == MAP_FAILED) {
        const auto error = errno;
        close(fd);
        errno = error;
        return nullptr;
    }
    directory->fd = fd;
    return directory;
}

extern "C" struct dirent* readdir(DIR* directory) {
    if (!directory) {
        errno = EINVAL;
        return nullptr;
    }
    static_assert(sizeof(struct dirent) == sizeof(tunix_dirent));
    const auto result =
        tunix_syscall6(TU_GETDENTS, directory->fd, reinterpret_cast<uintptr_t>(&directory->entry),
                       sizeof(directory->entry), 0, 0, 0);
    if (result <= 0) {
        if (result < 0)
            errno = int(-result);
        return nullptr;
    }
    return &directory->entry;
}

extern "C" int closedir(DIR* directory) {
    if (!directory) {
        errno = EINVAL;
        return -1;
    }
    const auto result = close(directory->fd);
    const auto error = errno;
    munmap(directory, 4096);
    errno = error;
    return result;
}

extern "C" void rewinddir(DIR* directory) {
    if (!directory) {
        errno = EINVAL;
        return;
    }
    lseek(directory->fd, 0, SEEK_SET);
}

extern "C" int dirfd(DIR* directory) {
    if (!directory) {
        errno = EINVAL;
        return -1;
    }
    return directory->fd;
}

#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

extern "C" int alphasort(const struct dirent** a, const struct dirent** b) {
    return strcoll((*a)->d_name, (*b)->d_name);
}

extern "C" int scandir(const char* path, struct dirent*** output,
                       int (*select)(const struct dirent*),
                       int (*compare)(const struct dirent**, const struct dirent**)) {
    auto* directory = opendir(path);
    if (!directory)
        return -1;
    const auto saved = errno;
    struct dirent** entries = nullptr;
    size_t count = 0, capacity = 0;
    int error = 0;
    for (;;) {
        errno = 0;
        auto* entry = readdir(directory);
        if (!entry) {
            error = errno;
            break;
        }
        if (select && !select(entry))
            continue;
        if (count == INT_MAX) {
            error = EOVERFLOW;
            break;
        }
        if (count == capacity) {
            const auto next = capacity ? capacity * 2 : 16;
            auto* grown =
                static_cast<struct dirent**>(reallocarray(entries, next, sizeof(*entries)));
            if (!grown) {
                error = ENOMEM;
                break;
            }
            entries = grown;
            capacity = next;
        }
        auto* copy = static_cast<struct dirent*>(malloc(sizeof(*entry)));
        if (!copy) {
            error = ENOMEM;
            break;
        }
        *copy = *entry;
        entries[count++] = copy;
    }
    if (closedir(directory) && !error)
        error = errno;
    if (error) {
        for (size_t i = 0; i < count; ++i)
            free(entries[i]);
        free(entries);
        errno = error;
        return -1;
    }
    // Adapt the POSIX typed callback without calling through an incompatible
    // function-pointer type. qsort_r's context is invocation-local and reentrant.
    if (compare && count > 1)
        qsort_r(
            entries, count, sizeof(*entries),
            [](const void* a, const void* b, void* context) {
                const auto fn = *static_cast<decltype(compare)*>(context);
                const auto* x = *static_cast<struct dirent* const*>(a);
                const auto* y = *static_cast<struct dirent* const*>(b);
                return fn(&x, &y);
            },
            &compare);
    *output = entries;
    errno = saved;
    return int(count);
}
