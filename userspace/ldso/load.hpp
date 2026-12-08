#pragma once
#include <tunix/abi.h>
#include <tunix/image_layout.hpp>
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
                      Open open_source, bool explicit_path = false, LoadPhase phase = LoadPhase::runtime) {
    error = nullptr;
    const auto length = strlen(name);
    const bool absolute = explicit_path && name[0] == '/';
    VERIFY(length && (absolute ? length < TU_PATH_MAX : length <= TU_NAME_MAX), "dependency name");
    for (size_t i = 0; i < length; ++i)
        VERIFY(absolute || name[i] != '/', "dependency path");
    char path[sizeof("/usr/lib/") + TU_NAME_MAX] = "/lib/";
    if (!absolute)
        memcpy(path + 5, name, length + 1);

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
        size_t header_bytes = 0;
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
                    munmap(headers, header_bytes);
            }
        }
    } staged;

    int fd = staged.fd = open_source(absolute ? name : path);
    // Only absence permits falling through: permissions and image-admission
    // failures on an existing /lib object must remain visible to the caller.
    if (fd < 0 && !absolute && errno == ENOENT) {
        memcpy(path, "/usr/lib/", 9);
        memcpy(path + 9, name, length + 1);
        fd = staged.fd = open_source(path);
    }
    VERIFY(fd >= 0, "dependency open");
    struct stat status;
    VERIFY(!fstat(fd, &status) && status.st_size >= int64_t(sizeof(Elf)),
           "dependency size");
    const auto bytes = size_t(status.st_size);
    // The descriptor pins one immutable source through both the metadata view
    // and the final image. No full-file read/copy or anonymous text staging.
    const auto* file =
        static_cast<const uint8_t*>(mmap(nullptr, bytes, PROT_READ, MAP_PRIVATE, fd, 0));
    staged.file = const_cast<uint8_t*>(file);
    staged.file_bytes = bytes;
    VERIFY(file != MAP_FAILED, "source mapping");
    const auto& elf = *reinterpret_cast<const Elf*>(file);
    VERIFY(image_header(elf, bytes), "dependency ELF");
    VERIFY(tunix::elf::shadow_stack_property(file, bytes, elf.phoff, elf.phnum, elf.phentsize),
           "dependency requires SHSTK property");
    const auto* phdr = reinterpret_cast<const Phdr*>(file + elf.phoff);
    ImageLayout layout;
    VERIFY(image_layout(elf, phdr, bytes, layout), "segment geometry");
    const auto end = layout.bytes;
    Object object;
#ifdef TUNIX_LDSO_TEST
    // Host-only emulation for parser tests. Production always uses the atomic
    // checked image-map operation; it has no anonymous-copy fallback.
    auto* memory = static_cast<uint8_t*>(
        mmap(nullptr, end, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
#else
    const auto mapped = tunix_syscall6(TU_IMAGE_MAP, fd, 0, 0, 0, 0, 0);
    auto* memory =
        mapped < 0 ? static_cast<uint8_t*>(MAP_FAILED) : reinterpret_cast<uint8_t*>(mapped);
#endif
    staged.image = memory;
    staged.image_bytes = end;
    VERIFY(memory != MAP_FAILED, "dependency allocation");
    object.base = uintptr_t(memory);
    object.mapped_bytes = end;
    object.count = elf.phnum;
    // Keep a private, read-only header copy; it does not depend on PT_PHDR.
    // Keep short names in the v1 handoff. Longer names share the header
    // mapping and have exactly the same read-only lifetime.
    object.extended_name_bytes = length >= sizeof(object.name) ? length + 1 : 0;
    staged.header_bytes = header_bytes(object.count, object.extended_name_bytes);
    auto* headers = static_cast<Phdr*>(
        mmap(nullptr, staged.header_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    staged.headers = headers;
    VERIFY(headers != MAP_FAILED, "header allocation");
    memcpy(headers, phdr, elf.phnum * sizeof(Phdr));
    object.phdr = headers;
    if (object.extended_name_bytes)
        memcpy(headers + object.count, name, length + 1);
    else
        memcpy(object.name, name, length + 1);
#ifdef TUNIX_LDSO_TEST
    for (unsigned i = 0; i < object.count; ++i)
        if (phdr[i].type == 1)
            memcpy(memory + phdr[i].address, file + phdr[i].offset, phdr[i].file_bytes);
#endif
    munmap(const_cast<uint8_t*>(file), bytes);
    staged.file = MAP_FAILED;
    VERIFY(!mprotect(headers, staged.header_bytes, PROT_READ), "header protection");
    if (!inspect(object, extent, error, phase))
        return false;
    output = object;
    staged.committed = true;
    return true;
}

inline bool load(const char* name, Object& output, size_t& extent, const char*& error,
                 bool explicit_path = false, LoadPhase phase = LoadPhase::runtime) {
    return load_with_source(name, output, extent, error, [](const char* path) {
#ifdef TUNIX_LDSO_TEST
        constexpr unsigned image_flag = 0;
#else
        // Explicit admission pins an immutable source lease through every mapping.
        constexpr unsigned image_flag = O_TUNIX_IMAGE_SOURCE;
#endif
        return open(path, O_RDONLY | O_CLOEXEC | image_flag);
    }, explicit_path, phase);
}

#undef VERIFY
}
