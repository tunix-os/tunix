// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "home.hpp"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace service::users::home {
namespace {
enum class Operation { copy, transfer, discard };

/** Owns one live directory iterator at each depth. Temporary state follows
 * the tree, while descriptor and filesystem admission govern real resources.
 */
class Walk {
    struct Frame {
        Frame* parent;
        DIR* stream;
        int target;
        struct stat info;
        char name[sizeof(dirent::d_name)];
    };

    uint32_t owner_, uid_, gid_;
    Operation operation_;
    Frame* top_ = nullptr;
    struct stat destination_{};

    static bool same_inode(const struct stat& a, const struct stat& b) {
        return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
    }

    bool trusted(const struct stat& info) const {
        return (info.st_uid == owner_ ||
                (operation_ == Operation::transfer && info.st_uid == uid_)) &&
               (operation_ != Operation::copy || S_ISLNK(info.st_mode) || !(info.st_mode & 0022));
    }

    // Takes ownership of source and target on either return path.
    int descend(int source, int target, const char* name) {
        struct stat info{};
        int error = 0;
        if (fstat(source, &info))
            error = errno;
        else if (!S_ISDIR(info.st_mode) || !trusted(info))
            error = EPERM;
        else if (operation_ == Operation::copy && same_inode(info, destination_))
            error = ELOOP;
        for (auto* parent = top_; parent && !error; parent = parent->parent)
            if (same_inode(info, parent->info))
                error = ELOOP;

        auto* frame = error ? nullptr : static_cast<Frame*>(malloc(sizeof(Frame)));
        if (!error && !frame)
            error = ENOMEM;
        DIR* stream = error ? nullptr : fdopendir(source);
        if (!error && !stream)
            error = errno;
        if (error) {
            free(frame);
            close(source);
            if (target >= 0)
                close(target);
            return error;
        }
        *frame = {top_, stream, target, info, {}};
        if (name)
            strcpy(frame->name, name);
        top_ = frame;
        return 0;
    }

    int ascend(bool finish) {
        auto* frame = top_;
        top_ = frame->parent;
        int error = 0;
        if (finish && operation_ == Operation::copy && top_ &&
            (fchmod(frame->target, frame->info.st_mode & 0777) || fsync(frame->target)))
            error = errno;
        closedir(frame->stream);
        if (frame->target >= 0)
            close(frame->target);
        if (finish && top_ && operation_ == Operation::discard &&
            unlinkat(dirfd(top_->stream), frame->name, AT_REMOVEDIR))
            error = errno;
        if (finish && top_ && operation_ == Operation::transfer &&
            fchownat(dirfd(top_->stream), frame->name, uid_, gid_, AT_SYMLINK_NOFOLLOW))
            error = errno;
        free(frame);
        return error;
    }

    int open_child(int source, int destination, const char* name) {
        constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        const int child = openat(source, name, flags);
        if (child < 0)
            return errno;
        int target = -1;
        if (operation_ == Operation::copy) {
            if (!mkdirat(destination, name, 0700))
                target = openat(destination, name, flags);
            if (target < 0) {
                const int error = errno;
                close(child);
                return error;
            }
        }
        return descend(child, target, name);
    }

    int copy_file(int source, int destination, const char* name) {
        const int input = openat(source, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (input < 0)
            return errno;
        struct stat info{};
        int error = 0;
        if (fstat(input, &info))
            error = errno;
        else if (!S_ISREG(info.st_mode) || !trusted(info))
            error = EPERM;

        const int output = error
                               ? -1
                               : openat(destination, name,
                                        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (!error && output < 0)
            error = errno;
        char buffer[8192];
        while (!error) {
            const auto count = read(input, buffer, sizeof(buffer));
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                error = count < 0 ? errno : 0;
                break;
            }
            for (size_t offset = 0; offset < size_t(count);) {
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
        if (output >= 0)
            close(output);
        close(input);
        return error;
    }

    static int copy_link(int source, int destination, const char* name) {
        char target[PATH_MAX];
        const auto size = readlinkat(source, name, target, sizeof(target));
        if (size < 0)
            return errno;
        if (size == sizeof(target))
            return ENAMETOOLONG;
        target[size] = 0;
        return symlinkat(target, destination, name) ? errno : 0;
    }

    int step() {
        auto& frame = *top_;
        errno = 0;
        const auto* entry = readdir(frame.stream);
        if (!entry)
            return errno ? errno : ascend(true);
        const char* name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, ".."))
            return 0;
        const int source = dirfd(frame.stream);
        struct stat info{};
        if (fstatat(source, name, &info, AT_SYMLINK_NOFOLLOW))
            return errno;
        if (!trusted(info))
            return EPERM;
        if (S_ISDIR(info.st_mode))
            return open_child(source, frame.target, name);
        if (!S_ISREG(info.st_mode) && !S_ISLNK(info.st_mode))
            return ENOTSUP;
        switch (operation_) {
        case Operation::copy:
            return S_ISLNK(info.st_mode) ? copy_link(source, frame.target, name)
                                         : copy_file(source, frame.target, name);
        case Operation::transfer:
            return fchownat(source, name, uid_, gid_, AT_SYMLINK_NOFOLLOW) ? errno : 0;
        case Operation::discard:
            return unlinkat(source, name, 0) ? errno : 0;
        }
        return EINVAL;
    }

public:
    Walk(uint32_t owner, uint32_t uid, uint32_t gid, Operation operation)
        : owner_(owner), uid_(uid), gid_(gid), operation_(operation) {}

    int directory(int source, int destination) {
        constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        const int root = openat(source, ".", flags);
        if (root < 0)
            return errno;
        // Own both root handles so descent and error unwinding use one path.
        const int target = destination < 0 ? -1 : openat(destination, ".", flags);
        if (destination >= 0 && (target < 0 || fstat(target, &destination_))) {
            const int error = errno;
            if (target >= 0)
                close(target);
            close(root);
            return error;
        }
        int error = descend(root, target, nullptr);
        while (top_ && !error)
            error = step();
        while (top_)
            ascend(false);
        return error;
    }
};
}

int populate(int destination, int skeleton, uint32_t owner) {
    Walk walk{owner, 0, 0, Operation::copy};
    const int error = walk.directory(skeleton, destination);
    return error ? error : fsync(destination) ? errno : 0;
}

int transfer(int destination, uint32_t owner, uint32_t uid, uint32_t gid) {
    Walk walk{owner, uid, gid, Operation::transfer};
    return walk.directory(destination, -1);
}

int discard(int destination, uint32_t owner) {
    Walk walk{owner, 0, 0, Operation::discard};
    return walk.directory(destination, -1);
}
}
