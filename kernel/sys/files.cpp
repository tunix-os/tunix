#include "../proc/user_internal.hpp"
#include <kernel/vfs.hpp>

namespace kernel::user {
namespace {
struct Buffer {
    Space& space;
    uintptr_t address;

    static bool out(void* pointer, size_t offset, const void* source, size_t bytes) {
        auto& buffer = *static_cast<Buffer*>(pointer);
        return offset <= UINTPTR_MAX - buffer.address &&
               copy_to(buffer.space, buffer.address + offset, source, bytes);
    }

    static bool in(void* pointer, size_t offset, void* destination, size_t bytes) {
        auto& buffer = *static_cast<Buffer*>(pointer);
        return offset <= UINTPTR_MAX - buffer.address &&
               copy_from(buffer.space, destination, buffer.address + offset, bytes);
    }
};

struct Pin {
    vfs::File* file;

    ~Pin() {
        vfs::put(file);
    }
};

long pathname(Space& space, uintptr_t address, char* output, size_t capacity) {
    // Stop exactly at NUL; never demand that bytes beyond a valid string are
    // mapped. Bounded byte copies avoid a speculative read into the next page.
    for (size_t i = 0; i < capacity; ++i) {
        if (i > UINTPTR_MAX - address || !copy_from(space, output + i, address + i, 1))
            return -TU_EFAULT;
        if (!output[i])
            return 0;
    }
    return -TU_ENAMETOOLONG;
}

long base_directory(Process& process, int fd, const char* name, vfs::Dentry*& base) {
    if (*name == '/' || fd == TU_AT_FDCWD) {
        base = __atomic_load_n(&process.cwd, __ATOMIC_ACQUIRE);
        return 0;
    }
    Pin pin{};
    const auto error = vfs::get(*process.files, fd, TU_RIGHT_LOOKUP, pin.file);
    if (error)
        return error;
    if (!vfs::directory(*pin.file->node))
        return -TU_ENOTDIR;
    base = pin.file->entry; // Immortal bootstrap node; pin need not span lookup.
    return 0;
}
}

long file_syscall(int operation, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    auto& process = *current_task()->process;
    auto& files = *process.files;
    if (operation == TU_OPEN || operation == TU_OPENAT || operation == TU_STAT ||
        operation == TU_FSTATAT || operation == TU_CHDIR) {
        const bool at = operation == TU_OPENAT || operation == TU_FSTATAT;
        const int dirfd = at ? int(a) : TU_AT_FDCWD;
        char name[1024];
        const auto error = pathname(*process.space, at ? b : a, name, sizeof(name));
        if (error)
            return error;
        vfs::Dentry* base;
        const auto base_error = base_directory(process, dirfd, name, base);
        if (base_error)
            return base_error;
        if (operation == TU_OPEN || operation == TU_OPENAT)
            return vfs::open(files, base, name, unsigned(at ? c : b));
        if (operation == TU_FSTATAT && (d & ~uint64_t(TU_AT_SYMLINK_NOFOLLOW)))
            return -TU_EINVAL;
        vfs::Dentry* node;
        const auto lookup_error = vfs::resolve(base, name, node);
        if (lookup_error)
            return lookup_error;
        if (operation == TU_CHDIR) {
            if (!vfs::directory(*node))
                return -TU_ENOTDIR;
            __atomic_store_n(&process.cwd, node, __ATOMIC_RELEASE);
            return 0;
        }
        tunix_stat status;
        vfs::stat(*node, status);
        return copy_to(*process.space, at ? c : b, &status, sizeof(status)) ? 0 : -TU_EFAULT;
    }
    if (operation == TU_GETCWD) {
        char name[1024];
        const auto result =
            vfs::path(*__atomic_load_n(&process.cwd, __ATOMIC_ACQUIRE), name, sizeof(name));
        if (result < 0)
            return result;
        if (uint64_t(result) > b)
            return -TU_ERANGE;
        return copy_to(*process.space, a, name, size_t(result)) ? result : -TU_EFAULT;
    }
    if (operation == TU_CLOSE)
        return vfs::close(files, int(a));
    if (operation == TU_DUP)
        return vfs::duplicate(files, int(a), 0, -1, false);
    if (operation == TU_DUP2) {
        if (int(b) < 0)
            return -TU_EBADF;
        return vfs::duplicate(files, int(a), 0, int(b), false);
    }
    if (operation == TU_FCNTL)
        return vfs::fcntl(files, int(a), int(b), c);
    if (operation == TU_FD_RIGHTS_LIMIT)
        return vfs::rights_limit(files, int(a), b);
    if (operation == TU_FD_RIGHTS_GET) {
        uint64_t rights;
        const auto error = vfs::rights_get(files, int(a), rights);
        if (error)
            return error;
        return copy_to(*process.space, b, &rights, sizeof(rights)) ? 0 : -TU_EFAULT;
    }
    uint64_t required;
    switch (operation) {
    case TU_READ:
        required = TU_RIGHT_READ;
        break;
    case TU_WRITE:
        required = TU_RIGHT_WRITE;
        break;
    case TU_IOCTL:
        required = TU_RIGHT_IOCTL;
        break;
    case TU_LSEEK:
        required = TU_RIGHT_SEEK;
        break;
    case TU_GETDENTS:
        required = TU_RIGHT_READDIR;
        break;
    case TU_FCHDIR:
        required = TU_RIGHT_CHDIR;
        break;
    case TU_FSTAT:
        required = TU_RIGHT_STAT;
        break;
    default:
        return -TU_ENOSYS;
    }
    Pin pin{};
    const auto error = vfs::get(files, int(a), required, pin.file);
    if (error)
        return error;
    Buffer buffer{*process.space, operation == TU_IOCTL ? c : b};
    vfs::Transfer transfer{&buffer, Buffer::out, Buffer::in};
    switch (operation) {
    case TU_READ:
        return vfs::read(*pin.file, transfer, c);
    case TU_WRITE:
        return vfs::write(*pin.file, transfer, c);
    case TU_IOCTL:
        return vfs::ioctl(*pin.file, b, transfer, c);
    case TU_LSEEK:
        return vfs::seek(*pin.file, int64_t(b), int(c));
    case TU_GETDENTS:
        return vfs::entries(*pin.file, transfer, c);
    case TU_FCHDIR:
        if (!vfs::directory(*pin.file->node))
            return -TU_ENOTDIR;
        __atomic_store_n(&process.cwd, pin.file->entry, __ATOMIC_RELEASE);
        return 0;
    case TU_FSTAT: {
        tunix_stat status;
        vfs::stat(*pin.file->node, status);
        return copy_to(*process.space, b, &status, sizeof(status)) ? 0 : -TU_EFAULT;
    }
    default:
        return -TU_ENOSYS;
    }
}
}
