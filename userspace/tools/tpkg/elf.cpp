#include <string.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <tunix/driver_contract.hpp>
#include <sys/stat.h>
#include <tunix/elf_properties.hpp>
#include <unistd.h>

using tunix::elf::little;

namespace {
struct Program {
    uint32_t type;
    uint64_t offset, address, size;
};

bool segment_contains(const Program& program, uint64_t address, uint64_t length)
{
    return address >= program.address && address - program.address <= program.size &&
           length <= program.size - (address - program.address);
}
}

extern "C" int tpkg_inspect_image(int fd, const char* path, mode_t mode,
                                  void (*dependency)(void*, const char*), void* context)
{
    struct stat status{};
    if (fstat(fd, &status) || status.st_size < 0)
        return false;
    uint64_t bytes = status.st_size;
    uint8_t header[64];
    if (bytes < 4)
        return !dependency;
    auto read = [&](uint64_t offset, void* dest, size_t size) {
        return offset <= bytes && size <= bytes - offset &&
               pread(fd, dest, size, offset) == static_cast<ssize_t>(size);
    };
    if (!read(0, header, 4))
        return false;
    if (memcmp(header, "\177ELF", 4))
        return !dependency;
    if (!read(0, header, sizeof(header)) || header[4] != 2 || header[5] != 1 ||
        header[6] != 1 || little(header + 18, 2) != 62)
        return false;
    const unsigned type = little(header + 16, 2);
    const size_t length = strlen(path);
    if (type == 1 && !dependency) {
        const uint64_t sections = little(header + 40, 8);
        const unsigned count = little(header + 60, 2);
        return !strncmp(path, "usr/lib/", 8) && length > 2 && !strcmp(path + length - 2, ".o") &&
               !(mode & 0111) && little(header + 52, 2) == 64 && !little(header + 56, 2) &&
               little(header + 58, 2) == 64 && count && little(header + 62, 2) < count &&
               sections >= 64 && sections <= bytes && count <= (bytes - sections) / 64;
    }
    if (type != 3)
        return false;
    // objcopy retains the program layout in separate debug files. Admit
    // these as non-executable data only under the debugger's data directory.
    const bool driver = !strncmp(path, "usr/libexec/drivers/", 20) &&
                        length >= 4 && !strcmp(path + length - 4, "-drv");
    const bool debug = !dependency && !(mode & 07111) &&
                       !strncmp(path, "usr/lib/debug/", 14) &&
                       length > 6 && !strcmp(path + length - 6, ".debug");
    const uint64_t table = little(header + 32, 8);
    const unsigned stride = little(header + 54, 2), count = little(header + 56, 2);
    if (count > 128 || !tunix::elf::shadow_stack_property_read(read, bytes, table, count, stride))
        return false;

    Program loads[128]{};
    unsigned nloads = 0;
    Program dynamic{};
    for (unsigned i = 0; i < count; ++i) {
        uint8_t entry[56];
        if (!read(table + i * stride, entry, sizeof(entry)))
            return false;
        Program p{static_cast<uint32_t>(little(entry, 4)), little(entry + 8, 8),
                  little(entry + 16, 8), little(entry + 32, 8)};
        if (p.offset > bytes || p.size > bytes - p.offset)
            return false;
        if (debug) {
            if (p.size && ((p.type == 1 && (little(entry + 4, 4) & 1)) ||
                           p.type == 2 || p.type == 3))
                return false;
            continue;
        }
        if (p.type == 1)
            loads[nloads++] = p;
        if (p.type == 2)
            dynamic = p;
        if (p.type == 3) {
            static constexpr char interp[] = "/lib/ld-tunix.so";
            char name[sizeof(interp)];
            if (driver || p.size != sizeof(name) || !read(p.offset, name, sizeof(name)) ||
                memcmp(name, interp, sizeof(name)))
                return false;
            if (dependency)
                dependency(context, interp);
        }
    }

    if (debug)
        return true;

    uint64_t strings = 0, string_bytes = 0, needed[256];
    unsigned nneeded = 0;
    if (dynamic.size > 65536 || dynamic.size % 16)
        return false;
    for (uint64_t at = 0; at < dynamic.size; at += 16) {
        uint8_t entry[16];
        if (!read(dynamic.offset + at, entry, sizeof(entry)))
            return false;
        auto tag = little(entry, 8), value = little(entry + 8, 8);
        if (!tag)
            break;
        switch (tag) {
        case 1: // DT_NEEDED
            if (driver || nneeded == 256)
                return false;
            needed[nneeded++] = value;
            break;
        case 5: strings = value; break;
        case 10: string_bytes = value; break;
        case 16: // DT_SYMBOLIC
        case 0x6ffffffc: // DT_VERDEF
        case 0x6ffffffe: // DT_VERNEED
            return false;
        case 30:
            if (value & 2) // DF_SYMBOLIC
                return false;
        }
    }
    if (!nneeded)
        return true;
    for (unsigned i = 0; i < nloads; ++i) {
        const auto& load = loads[i];
        if (!segment_contains(load, strings, string_bytes))
            continue;
        for (unsigned j = 0; j < nneeded; ++j) {
            char name[256];
            if (needed[j] >= string_bytes)
                return false;
            uint64_t size = string_bytes - needed[j];
            if (size > sizeof(name))
                size = sizeof(name);
            if (!read(load.offset + (strings - load.address) + needed[j], name, size) ||
                !memchr(name, 0, size) || !*name || strchr(name, '/') || !strcmp(name, "libc.so.6"))
                return false;
            if (dependency)
                dependency(context, name);
        }
        return true;
    }
    return false;
}

// Compare with the installed core, which can differ from the booted core
// during an upgrade. Controlled launch independently checks the running ABI.
static bool installed_contract(int fd)
{
    struct stat st{};
    if (fstat(fd, &st) || st.st_size < 64) return false;
    const size_t bytes = st.st_size;
    auto* image = static_cast<uint8_t*>(mmap(nullptr, bytes, PROT_READ, MAP_PRIVATE, fd, 0));
    if (image == MAP_FAILED) return false;
    DIR* profiles = opendir("/usr/share/tunix/driver-abi");
    bool found = false;
    while (profiles && !found) {
        auto* entry = readdir(profiles);
        if (!entry) break;
        const char* name = entry->d_name;
        size_t length = strlen(name);
        if (length <= 5 || strcmp(name + length - 5, ".json")) continue;
        int catalog = openat(dirfd(profiles), name, O_RDONLY | O_NOFOLLOW);
        if (catalog < 0) continue;
        if (!fstat(catalog, &st) && st.st_size > 1) {
            size_t size = st.st_size;
            char* data = static_cast<char*>(malloc(size));
            found = data && pread(catalog, data, size, 0) == ssize_t(size) && data[size-1] == '\n' &&
                    tunix::driver::matches_contract(image, bytes, data, size-1);
            free(data);
        }
        close(catalog);
    }
    if (profiles) closedir(profiles);
    munmap(image, bytes);
    return found;
}

extern "C" int tpkg_elf_compatible(int fd, const char* path, mode_t mode)
{
    if (!tpkg_inspect_image(fd, path, mode, nullptr, nullptr)) return false;
    const size_t n = strlen(path);
    if (!strncmp(path, "usr/libexec/drivers/", 20) && n >= 4 && !strcmp(path+n-4, "-drv"))
        return (mode & 0111) && installed_contract(fd);
    return true;
}
