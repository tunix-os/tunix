#pragma once
#include <tunix/loader_object.hpp>
#include <tunix/elf_properties.hpp>
#include <errno.h>

// Include after the native (or host-test) syscall declarations. No allocator,
// locks, TLS, exceptions, or nonlocal jumps are needed during image staging.
namespace tunix::loader {
#define VERIFY(condition, message)                                                                 \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            error = message;                                                                       \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

/** Stage an immutable image without publishing a partial object on failure.
 * Open returns an owned descriptor or -1 with errno. Basename lookup falls
 * through to /usr/lib only for ENOENT. Explicit absolute paths are permitted
 * for a direct dlopen request, never for its DT_NEEDED dependencies.
 */
template <class Open>
bool load_with_source(const char* name, Object& output, size_t& extent, const char*& error,
                      Open open_source, bool explicit_path = false) {
    error = nullptr;
    const auto length = strlen(name);
    VERIFY(length && length < sizeof(Object::name), "dependency name");
    const bool absolute = explicit_path && name[0] == '/';
    for (size_t i = 0; i < length; ++i)
        VERIFY(absolute || name[i] != '/', "dependency path");
    char path[128] = "/lib/";
    memcpy(path + (absolute ? 0 : 5), name, length + 1);

    // Keep provisional resources outside the live graph. Startup failure still
    // terminates the process; the same staging ownership supports recoverable
    // runtime loading and host-test rejection without leaked mappings or IDs.
    struct Staging {
        int fd = -1;
        void* file = MAP_FAILED;
        size_t file_bytes = 0;
        void* image = MAP_FAILED;
        size_t image_bytes = 0;
        void* headers = MAP_FAILED;
        bool committed = false;

        ~Staging() {
            if (fd >= 0)
                close(fd);
            if (file != MAP_FAILED)
                munmap(file, file_bytes);
            if (!committed) {
                if (image != MAP_FAILED)
                    munmap(image, image_bytes);
                if (headers != MAP_FAILED)
                    munmap(headers, 4096);
            }
        }
    } staged;

    int fd = staged.fd = open_source(path);
    // Only absence permits falling through: permissions and image-admission
    // failures on an existing /lib object must remain visible to the caller.
    if (fd < 0 && !absolute && errno == ENOENT) {
        memcpy(path, "/usr/lib/", 9);
        memcpy(path + 9, name, length + 1);
        fd = staged.fd = open_source(path);
    }
    VERIFY(fd >= 0, "dependency open");
    struct stat status;
    VERIFY(!fstat(fd, &status) && status.st_size >= int64_t(sizeof(Elf)) &&
               status.st_size <= 16 * 1024 * 1024,
           "dependency size");
    const auto bytes = size_t(status.st_size);
    auto* file = static_cast<uint8_t*>(
        mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    staged.file = file;
    staged.file_bytes = bytes;
    VERIFY(file != MAP_FAILED, "file allocation");
    size_t done = 0;
    while (done < bytes) {
        const auto n = read(fd, file + done, bytes - done);
        VERIFY(n > 0, "dependency read");
        done += n;
    }
    close(fd);
    staged.fd = -1;
    const auto& elf = *reinterpret_cast<const Elf*>(file);
    VERIFY(elf.ident[0] == 0x7f && elf.ident[1] == 'E' && elf.ident[2] == 'L' &&
               elf.ident[3] == 'F' && elf.ident[4] == 2 && elf.ident[5] == 1 && elf.ident[6] == 1 &&
               elf.type == 3 && elf.machine == 62 && elf.version == 1 &&
               elf.ehsize == sizeof(Elf) && elf.phentsize == sizeof(Phdr) && elf.phnum &&
               elf.phnum <= 32 && !(elf.phoff % alignof(Phdr)) && elf.phoff <= bytes &&
               elf.phnum * sizeof(Phdr) <= bytes - elf.phoff,
           "dependency ELF");
    VERIFY(tunix::elf::shadow_stack_property(file, bytes, elf.phoff, elf.phnum, elf.phentsize),
           "dependency requires SHSTK property");
    auto* phdr = reinterpret_cast<const Phdr*>(file + elf.phoff);
    uintptr_t end = 0;
    for (unsigned i = 0; i < elf.phnum; ++i) {
        const auto& p = phdr[i];
        VERIFY(p.offset <= bytes && p.file_bytes <= bytes - p.offset &&
                   p.file_bytes <= p.memory_bytes && p.memory_bytes <= UINT64_MAX - p.address,
               "segment bounds");
        if (p.type != 1)
            continue;
        VERIFY(p.address <= (1u << 26) && p.memory_bytes <= (1u << 26) - p.address &&
                   (p.flags & 4) && (p.flags & 3) != 3 && (p.address & 4095) == (p.offset & 4095) &&
                   p.alignment <= 4096 && (!p.alignment || !(p.alignment & (p.alignment - 1))),
               "segment geometry");
        const auto limit = (p.address + p.memory_bytes + 4095) & ~uintptr_t(4095);
        for (unsigned j = 0; j < i; ++j) {
            const auto& previous = phdr[j];
            if (previous.type == 1 && previous.memory_bytes)
                VERIFY(
                    limit <= (previous.address & ~uintptr_t(4095)) ||
                        (p.address & ~uintptr_t(4095)) >=
                            ((previous.address + previous.memory_bytes + 4095) & ~uintptr_t(4095)),
                    "overlapping segments");
        }
        if (limit > end)
            end = limit;
    }
    VERIFY(end, "empty dependency");
    Object object;
    auto* memory = static_cast<uint8_t*>(
        mmap(nullptr, end, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    staged.image = memory;
    staged.image_bytes = end;
    VERIFY(memory != MAP_FAILED, "dependency allocation");
    object.base = uintptr_t(memory);
    object.mapped_bytes = end;
    object.count = elf.phnum;
    // Keep a private, read-only header copy; it does not depend on PT_PHDR.
    auto* headers = static_cast<Phdr*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    staged.headers = headers;
    VERIFY(headers != MAP_FAILED, "header allocation");
    memcpy(headers, phdr, elf.phnum * sizeof(Phdr));
    object.phdr = headers;
    memcpy(object.name, name, length + 1);
    for (unsigned i = 0; i < object.count; ++i)
        if (phdr[i].type == 1)
            memcpy(memory + phdr[i].address, file + phdr[i].offset, phdr[i].file_bytes);
    munmap(file, bytes);
    staged.file = MAP_FAILED;
    VERIFY(!mprotect(headers, 4096, PROT_READ), "header protection");
    if (!inspect(object, extent, error))
        return false;
    output = object;
    staged.committed = true;
    return true;
}

inline bool load(const char* name, Object& output, size_t& extent, const char*& error,
                 bool explicit_path = false) {
    return load_with_source(name, output, extent, error, [](const char* path) {
#ifdef TUNIX_LDSO_TEST
        constexpr unsigned image_flag = 0;
#else
        // Native admission pins a stable executable-source snapshot.
        constexpr unsigned image_flag = O_TUNIX_IMAGE;
#endif
        return open(path, O_RDONLY | O_CLOEXEC | image_flag);
    }, explicit_path);
}

#undef VERIFY
}
