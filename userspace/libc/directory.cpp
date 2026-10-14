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
