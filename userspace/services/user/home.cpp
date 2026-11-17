#include "home.hpp"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace service::users::home {
namespace {
constexpr unsigned maximum_entries = 256, maximum_depth = 8;
constexpr uint64_t maximum_bytes = 4 * 1024 * 1024;
enum class Operation { copy, transfer, discard };

struct Walk {
    uint32_t owner, uid, gid;
    unsigned entries = 0;
    uint64_t bytes = 0;

    int directory(int source, int destination, unsigned depth, Operation operation) {
        if (depth > maximum_depth)
            return E2BIG;
        struct stat root{};
        if (fstat(source, &root))
            return errno;
        if (!S_ISDIR(root.st_mode) ||
            (root.st_uid != owner && (operation != Operation::transfer || root.st_uid != uid)) ||
            (operation == Operation::copy && (root.st_mode & 0022)))
            return EPERM;
        const int scan = openat(source, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        DIR* stream = scan < 0 ? nullptr : fdopendir(scan);
        if (!stream) {
            const int error = errno;
            if (scan >= 0)
                close(scan);
            return error;
        }
        int error = 0;
        for (;;) {
            errno = 0;
            const dirent* entry = readdir(stream);
            if (!entry) {
                error = errno;
                break;
            }
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
                continue;
            if (++entries > maximum_entries) {
                error = E2BIG;
                break;
            }
            struct stat info{};
            if (fstatat(source, entry->d_name, &info, AT_SYMLINK_NOFOLLOW)) {
                error = errno;
                break;
            }
            // During recovery some children may already have been transferred;
            // the outer root-owned 0700 directory still excludes their owner.
            if (info.st_uid != owner && (operation != Operation::transfer || info.st_uid != uid)) {
                error = EPERM;
                break;
            }
            if (operation == Operation::copy && !S_ISLNK(info.st_mode) && (info.st_mode & 0022)) {
                error = EPERM;
                break;
            }
            if (S_ISDIR(info.st_mode)) {
                const int child =
                    openat(source, entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                int target = -1;
                if (child < 0)
                    error = errno;
                if (!error && operation == Operation::copy) {
                    if (mkdirat(destination, entry->d_name, 0700))
                        error = errno;
                    else {
                        target = openat(destination, entry->d_name,
                                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                        if (target < 0)
                            error = errno;
                    }
                }
                if (!error)
                    error = directory(child, target, depth + 1, operation);
                if (!error && operation == Operation::copy &&
                    (fchmod(target, info.st_mode & 0777) || fsync(target)))
                    error = errno;
                if (target >= 0)
                    close(target);
                if (child >= 0)
                    close(child);
                if (!error && operation == Operation::discard &&
                    unlinkat(source, entry->d_name, AT_REMOVEDIR))
                    error = errno;
            } else if (operation == Operation::copy && S_ISREG(info.st_mode)) {
                if (info.st_size < 0 || uint64_t(info.st_size) > maximum_bytes - bytes)
                    error = E2BIG;
                const int input =
                    error ? -1 : openat(source, entry->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                if (!error && input < 0)
                    error = errno;
                const int output =
                    error ? -1
                          : openat(destination, entry->d_name,
                                   O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
                if (!error && output < 0)
                    error = errno;
                char buffer[8192];
                while (!error) {
                    const auto count = read(input, buffer, sizeof(buffer));
                    if (count < 0 && errno == EINTR)
                        continue;
                    if (count < 0) {
                        error = errno;
                        break;
                    }
                    if (!count)
                        break;
                    if (uint64_t(count) > maximum_bytes - bytes) {
                        error = E2BIG;
                        break;
                    }
                    bytes += uint64_t(count);
                    size_t offset = 0;
                    while (offset < size_t(count)) {
                        const auto written = write(output, buffer + offset, size_t(count) - offset);
                        if (written < 0 && errno == EINTR)
                            continue;
                        if (written <= 0) {
                            error = written < 0 ? errno : EIO;
                            break;
                        }
                        offset += size_t(written);
                    }
                }
                if (!error && (fchmod(output, info.st_mode & 0777) || fsync(output)))
                    error = errno;
                if (input >= 0)
                    close(input);
                if (output >= 0)
                    close(output);
            } else if (operation == Operation::copy && S_ISLNK(info.st_mode)) {
                char target[4097];
                const auto size = readlinkat(source, entry->d_name, target, sizeof(target) - 1);
                if (size < 0)
                    error = errno;
                else if (size == sizeof(target) - 1)
                    error = ENAMETOOLONG;
                else {
                    target[size] = 0;
                    if (symlinkat(target, destination, entry->d_name))
                        error = errno;
                }
            } else if (!S_ISREG(info.st_mode) && !S_ISLNK(info.st_mode)) {
                error = ENOTSUP;
            }
            if (!error && operation == Operation::transfer &&
                fchownat(source, entry->d_name, uid, gid, AT_SYMLINK_NOFOLLOW))
                error = errno;
            if (!error && operation == Operation::discard && !S_ISDIR(info.st_mode) &&
                unlinkat(source, entry->d_name, 0))
                error = errno;
            if (error)
                break;
        }
        closedir(stream);
        return error;
    }
};
}

int populate(int destination, int skeleton, uint32_t owner) {
    Walk walk{owner, 0, 0};
    const int error = walk.directory(skeleton, destination, 0, Operation::copy);
    return error ? error : fsync(destination) ? errno : 0;
}

int transfer(int destination, uint32_t owner, uint32_t uid, uint32_t gid) {
    Walk walk{owner, uid, gid};
    return walk.directory(destination, -1, 0, Operation::transfer);
}

int discard(int destination, uint32_t owner) {
    Walk walk{owner, 0, 0};
    return walk.directory(destination, -1, 0, Operation::discard);
}
}
