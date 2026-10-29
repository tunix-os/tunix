#include <tunix/elf_properties.hpp>
#include <tunix/tls_layout.hpp>
#ifdef TUNIX_LDSO_TEST
#include <cstdint>
#include <cstring>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#else
#include <tunix.h>
#endif

// Native ELF64 interpreter: bounded startup graph, eager relocations and static
// TLS. No environment search paths, lazy binding, dlopen, symbol versions or IFUNC.
namespace {
struct Elf {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct Phdr {
    uint32_t type, flags;
    uint64_t offset, address, physical, file_bytes, memory_bytes, alignment;
};

struct Dynamic {
    int64_t tag;
    uint64_t value;
};

struct Symbol {
    uint32_t name;
    uint8_t info, other;
    uint16_t section;
    uint64_t value, size;
};

struct Rela {
    uint64_t offset, info;
    int64_t addend;
};

static_assert(sizeof(Elf) == 64 && sizeof(Phdr) == 56 && sizeof(Symbol) == 24 &&
              sizeof(Dynamic) == 16 && sizeof(Rela) == 24);

struct Object {
    uintptr_t base = 0;
    size_t mapped_bytes = 0;
    const Phdr* phdr = nullptr;
    unsigned count = 0;
    const Dynamic* dynamic = nullptr;
    size_t dynamic_count = 0;
    const Symbol* symbols = nullptr;
    size_t symbol_count = 0;
    const char* strings = nullptr;
    size_t string_bytes = 0;
    const Rela* rela = nullptr;
    size_t rela_bytes = 0;
    const Rela* plt = nullptr;
    size_t plt_bytes = 0;
    const Phdr* tls = nullptr;
    size_t tls_offset = 0;
    char name[96]{};
    unsigned initialization = 0;
};

Object objects[16];
unsigned object_count;
size_t tls_bytes;
const tunix::tls::Layout* tls_layout;
unsigned initialized[16], initialized_count;

[[noreturn]] void fail(const char* reason) {
#ifdef TUNIX_LDSO_TEST
    throw reason;
#else
    write(2, "ld.so: ", 7);
    write(2, reason, strlen(reason));
    write(2, "\n", 1);
    _exit(126);
#endif
}

void require(bool ok, const char* reason) {
    if (!ok)
        fail(reason);
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool range(const Object& object, uintptr_t address, size_t bytes, unsigned flags = 4) {
    if (address < object.base || bytes > UINTPTR_MAX - address)
        return false;
    const auto relative = address - object.base;
    for (unsigned i = 0; i < object.count; ++i) {
        const auto& p = object.phdr[i];
        if (p.type == 1 && (p.flags & flags) == flags && relative >= p.address &&
            relative - p.address <= p.memory_bytes &&
            bytes <= p.memory_bytes - (relative - p.address))
            return true;
    }
    return false;
}

uintptr_t pointer(const Object& object, uint64_t relative) {
    require(relative <= UINTPTR_MAX - object.base, "address overflow");
    return object.base + relative;
}

const char* string(const Object& object, size_t offset) {
    require(offset < object.string_bytes, "string offset");
    for (auto i = offset; i < object.string_bytes; ++i)
        if (!object.strings[i])
            return object.strings + offset;
    fail("unterminated string");
}

void inspect(Object& object) {
    for (unsigned i = 0; i < object.count; ++i) {
        const auto& p = object.phdr[i];
        if (p.type == 2) {
            require(!object.dynamic && p.memory_bytes <= 65536 &&
                        range(object, pointer(object, p.address), p.memory_bytes),
                    "dynamic range");
            object.dynamic = reinterpret_cast<const Dynamic*>(pointer(object, p.address));
            object.dynamic_count = p.memory_bytes / sizeof(Dynamic);
        }
        if (p.type == 7) {
            require(!object.tls && p.file_bytes <= p.memory_bytes && p.memory_bytes <= 65536 &&
                        p.alignment <= 4096 &&
                        (!p.alignment ||
                         (!(p.alignment & (p.alignment - 1)) && !(p.address % p.alignment))) &&
                        range(object, pointer(object, p.address), p.file_bytes),
                    "TLS range");
            object.tls = &p;
            const size_t alignment = p.alignment ? p.alignment : 1;
            tls_bytes = (tls_bytes + p.memory_bytes + alignment - 1) & ~(alignment - 1);
            object.tls_offset = tls_bytes;
        }
    }
    require(object.dynamic, "missing dynamic table");
    uintptr_t hash = 0;
    bool terminated = false;
    for (size_t i = 0; i < object.dynamic_count; ++i) {
        const auto d = object.dynamic[i];
        if (!d.tag) {
            terminated = true;
            break;
        }
        switch (d.tag) {
        case 4:
            hash = pointer(object, d.value);
            break;
        case 5:
            object.strings = reinterpret_cast<const char*>(pointer(object, d.value));
            break;
        case 6:
            object.symbols = reinterpret_cast<const Symbol*>(pointer(object, d.value));
            break;
        case 10:
            object.string_bytes = d.value;
            break;
        case 11:
            require(d.value == sizeof(Symbol), "symbol stride");
            break;
        case 7:
            object.rela = reinterpret_cast<const Rela*>(pointer(object, d.value));
            break;
        case 8:
            object.rela_bytes = d.value;
            break;
        case 9:
            require(d.value == sizeof(Rela), "relocation stride");
            break;
        case 23:
            object.plt = reinterpret_cast<const Rela*>(pointer(object, d.value));
            break;
        case 2:
            object.plt_bytes = d.value;
            break;
        case 20:
            require(d.value == 7, "PLT relocation format");
            break;
        case 30:
            require(!(d.value & ~uint64_t(8 | 16)), "unsupported dynamic flags");
            break;
        case 15: // RPATH/RUNPATH and symbolic binding are outside the fixed /lib policy.
        case 16:
        case 29:
        case 32: // Preinit arrays require a separate startup phase.
        case 33:
        case 17:
        case 22:
        case 35:
        case 36:
        case 0x6ffffff0:
        case 0x6ffffffe:
        case 0x6ffffffc:
            fail("unsupported relocation/version format");
        default:
            break;
        }
    }
    require(terminated && object.symbols && object.strings && hash && range(object, hash, 8),
            "dynamic metadata");
    object.symbol_count = reinterpret_cast<const uint32_t*>(hash)[1];
    require(object.symbol_count <= 65536 && object.string_bytes <= 1048576 &&
                range(object, uintptr_t(object.symbols), object.symbol_count * sizeof(Symbol)) &&
                range(object, uintptr_t(object.strings), object.string_bytes) &&
                object.rela_bytes <= 1048576 && object.plt_bytes <= 1048576 &&
                !(object.rela_bytes % sizeof(Rela)) && !(object.plt_bytes % sizeof(Rela)) &&
                (!object.rela_bytes || range(object, uintptr_t(object.rela), object.rela_bytes)) &&
                (!object.plt_bytes || range(object, uintptr_t(object.plt), object.plt_bytes)),
            "dynamic table bounds");
}

void needed(const char* name) {
    const auto length = strlen(name);
    require(length && length < sizeof(Object::name), "dependency name");
    for (size_t i = 0; i < length; ++i)
        require(name[i] != '/', "dependency path");
    for (unsigned i = 1; i < object_count; ++i)
        if (equal(name, objects[i].name))
            return;
    require(object_count < 16, "dependency limit");
    char path[128] = "/lib/";
    memcpy(path + 5, name, length + 1);
    // Native dependencies require a stable executable-source snapshot. Host
    // parser tests use host files and do not implement the Tunix open extension.
#ifdef TUNIX_LDSO_TEST
    constexpr unsigned image_flag = 0;
#else
    constexpr unsigned image_flag = O_TUNIX_IMAGE;
#endif
    const int fd = open(path, O_RDONLY | O_CLOEXEC | image_flag);
    require(fd >= 0, "dependency open");
    struct stat status;
    require(!fstat(fd, &status) && status.st_size >= int64_t(sizeof(Elf)) &&
                status.st_size <= 16 * 1024 * 1024,
            "dependency size");
    const auto bytes = size_t(status.st_size);
    auto* file = static_cast<uint8_t*>(
        mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    require(file != MAP_FAILED, "file allocation");
    size_t done = 0;
    while (done < bytes) {
        const auto n = read(fd, file + done, bytes - done);
        require(n > 0, "dependency read");
        done += n;
    }
    close(fd);
    const auto& elf = *reinterpret_cast<const Elf*>(file);
    require(elf.ident[0] == 0x7f && elf.ident[1] == 'E' && elf.ident[2] == 'L' &&
                elf.ident[3] == 'F' && elf.ident[4] == 2 && elf.ident[5] == 1 &&
                elf.ident[6] == 1 && elf.type == 3 && elf.machine == 62 && elf.version == 1 &&
                elf.ehsize == sizeof(Elf) && elf.phentsize == sizeof(Phdr) && elf.phnum &&
                elf.phnum <= 32 && elf.phoff <= bytes &&
                elf.phnum * sizeof(Phdr) <= bytes - elf.phoff,
            "dependency ELF");
    require(tunix::elf::shadow_stack_property(file, bytes, elf.phoff, elf.phnum, elf.phentsize),
            "dependency requires SHSTK property");
    auto* phdr = reinterpret_cast<const Phdr*>(file + elf.phoff);
    uintptr_t end = 0;
    for (unsigned i = 0; i < elf.phnum; ++i) {
        const auto& p = phdr[i];
        require(p.offset <= bytes && p.file_bytes <= bytes - p.offset &&
                    p.file_bytes <= p.memory_bytes && p.memory_bytes <= UINT64_MAX - p.address,
                "segment bounds");
        if (p.type != 1)
            continue;
        require(p.address <= (1u << 26) && p.memory_bytes <= (1u << 26) - p.address &&
                    (p.flags & 4) && (p.flags & 3) != 3 &&
                    (p.address & 4095) == (p.offset & 4095) && p.alignment <= 4096 &&
                    (!p.alignment || !(p.alignment & (p.alignment - 1))),
                "segment geometry");
        const auto limit = (p.address + p.memory_bytes + 4095) & ~uintptr_t(4095);
        for (unsigned j = 0; j < i; ++j) {
            const auto& previous = phdr[j];
            if (previous.type == 1 && previous.memory_bytes)
                require(
                    limit <= (previous.address & ~uintptr_t(4095)) ||
                        (p.address & ~uintptr_t(4095)) >=
                            ((previous.address + previous.memory_bytes + 4095) & ~uintptr_t(4095)),
                    "overlapping segments");
        }
        if (limit > end)
            end = limit;
    }
    require(end, "empty dependency");
    auto& object = objects[object_count++];
    auto* memory = static_cast<uint8_t*>(
        mmap(nullptr, end, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    require(memory != MAP_FAILED, "dependency allocation");
    object.base = uintptr_t(memory);
    object.mapped_bytes = end;
    object.count = elf.phnum;
    // Keep a private, read-only header copy; it does not depend on PT_PHDR.
    auto* headers = static_cast<Phdr*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    require(headers != MAP_FAILED, "header allocation");
    memcpy(headers, phdr, elf.phnum * sizeof(Phdr));
    object.phdr = headers;
    memcpy(object.name, name, length + 1);
    for (unsigned i = 0; i < object.count; ++i)
        if (phdr[i].type == 1)
            memcpy(memory + phdr[i].address, file + phdr[i].offset, phdr[i].file_bytes);
    munmap(file, bytes);
    require(!mprotect(headers, 4096, PROT_READ), "header protection");
    inspect(object);
}

extern "C" void* __tunix_tls_get_addr(const size_t* index) {
    require(tls_layout, "TLS layout");
    uintptr_t tp;
    asm volatile("mov %%fs:0,%0" : "=r"(tp));
    for (unsigned i = 0; i < tls_layout->count; ++i) {
        const auto& module = tls_layout->modules[i];
        if (module.id == index[0]) {
            require(index[1] < module.initialized + module.zero, "TLS offset");
            return reinterpret_cast<void*>(tp - module.offset + index[1]);
        }
    }
    fail("TLS module");
}

struct Definition {
    Object* object;
    const Symbol* symbol;
    uintptr_t value;
};

Definition resolve(Object& source, unsigned index) {
    require(index < source.symbol_count, "symbol index");
    const auto& requested = source.symbols[index];
    require((requested.info & 15) != 10, "IFUNC unsupported");
    if (requested.section && ((requested.info >> 4) == 0 || (requested.other & 3)))
        return {&source, &requested,
                requested.section == 0xfff1 ? requested.value : pointer(source, requested.value)};
    const auto* name = string(source, requested.name);
    if (equal(name, "__tls_get_addr"))
        return {nullptr, nullptr, uintptr_t(__tunix_tls_get_addr)};
    for (unsigned i = 0; i < object_count; ++i) {
        auto& object = objects[i];
        for (size_t j = 1; j < object.symbol_count; ++j) {
            const auto& symbol = object.symbols[j];
            if (symbol.section && (symbol.info >> 4) && !(symbol.other & 3) &&
                equal(name, string(object, symbol.name))) {
                require((symbol.info & 15) != 10, "IFUNC unsupported");
                return {&object, &symbol,
                        symbol.section == 0xfff1 ? symbol.value : pointer(object, symbol.value)};
            }
        }
    }
    require((requested.info >> 4) == 2, "unresolved symbol");
    return {};
}

void relocate(Object& object, const Rela* entries, size_t bytes) {
    for (size_t i = 0; i < bytes / sizeof(Rela); ++i) {
        const auto& r = entries[i];
        const unsigned type = uint32_t(r.info), index = r.info >> 32;
        if (!type)
            continue;
        auto* target = reinterpret_cast<uint64_t*>(pointer(object, r.offset));
        require(range(object, uintptr_t(target), 8, 6), "relocation target");
        if (type == 8) {
            require(!index, "relative symbol");
            *target = object.base + r.addend;
            continue;
        }
        if (!index && (type == 16 || type == 17 || type == 18)) {
            require(object.tls, "local TLS module");
            *target = type == 16   ? uint64_t(&object - objects + 1)
                      : type == 17 ? uint64_t(r.addend)
                                   : uint64_t(r.addend) - object.tls_offset;
            continue;
        }
        const auto definition = resolve(object, index);
        switch (type) {
        case 1:
            *target = definition.value + r.addend;
            break;
        case 6:
        case 7:
            *target = definition.value;
            break;
        case 16: // DTPMOD64
            require(definition.object, "TLS module definition");
            *target = definition.object - objects + 1;
            break;
        case 17: // DTPOFF64
            require(definition.symbol && (definition.symbol->info & 15) == 6, "TLS symbol");
            *target = definition.symbol->value + r.addend;
            break;
        case 18: // TPOFF64, variant II
            require(definition.object && definition.object->tls && definition.symbol &&
                        (definition.symbol->info & 15) == 6,
                    "static TLS symbol");
            *target = definition.symbol->value - definition.object->tls_offset + r.addend;
            break;
        default:
            fail("unsupported relocation");
        }
    }
}

void protect(Object& object) {
    // Library holes were writable only while staging. Reserve them as PROT_NONE
    // before restoring each segment's final permissions.
    if (object.mapped_bytes)
        require(!mprotect(reinterpret_cast<void*>(object.base), object.mapped_bytes, PROT_NONE),
                "library hole protection");
    for (unsigned i = 0; i < object.count; ++i) {
        const auto& p = object.phdr[i];
        if (p.type != 1 || !p.memory_bytes)
            continue;
        const auto begin = pointer(object, p.address & ~uintptr_t(4095));
        const auto end = pointer(object, (p.address + p.memory_bytes + 4095) & ~uintptr_t(4095));
        require(!mprotect(reinterpret_cast<void*>(begin), end - begin,
                          PROT_READ | ((p.flags & 2) ? PROT_WRITE : 0) |
                              ((p.flags & 1) ? PROT_EXEC : 0)),
                "segment protection");
    }
    for (unsigned i = 0; i < object.count; ++i) {
        const auto& p = object.phdr[i];
        if (p.type != 0x6474e552)
            continue;
        const auto begin = pointer(object, p.address & ~uintptr_t(4095));
        const auto end = pointer(object, (p.address + p.memory_bytes) & ~uintptr_t(4095));
        require(end >= begin && (!(end - begin) ||
                                 !mprotect(reinterpret_cast<void*>(begin), end - begin, PROT_READ)),
                "RELRO protection");
    }
}

void initialize_object(unsigned index) {
    auto& object = objects[index];
    if (object.initialization == 2)
        return;
    require(!object.initialization, "cyclic dependency graph");
    object.initialization = 1;
    for (size_t j = 0; j < object.dynamic_count && object.dynamic[j].tag; ++j) {
        if (object.dynamic[j].tag != 1)
            continue;
        const auto* name = string(object, object.dynamic[j].value);
        for (unsigned i = 1; i < object_count; ++i)
            if (equal(name, objects[i].name))
                initialize_object(i);
    }
    uintptr_t init = 0, array = 0;
    size_t bytes = 0;
    for (size_t j = 0; j < object.dynamic_count && object.dynamic[j].tag; ++j) {
        const auto d = object.dynamic[j];
        if (d.tag == 12)
            init = pointer(object, d.value);
        if (d.tag == 25)
            array = pointer(object, d.value);
        if (d.tag == 27)
            bytes = d.value;
    }
    if (init) {
        require(range(object, init, 1, 5), "initializer");
        reinterpret_cast<void (*)()>(init)();
    }
    require(!(bytes % 8) && bytes <= 65536 && (!bytes || range(object, array, bytes)),
            "initializer array");
    for (size_t j = 0; j < bytes / 8; ++j) {
        const auto function = reinterpret_cast<const uintptr_t*>(array)[j];
        require(range(object, function, 1, 5), "initializer target");
        reinterpret_cast<void (*)()>(function)();
    }

    object.initialization = 2;
    initialized[initialized_count++] = index;
}

extern "C" void initialize_image() {
    initialize_object(0);
}

extern "C" void finish_image() {
    for (unsigned i = initialized_count; i-- > 0;) {
        const auto& object = objects[initialized[i]];
        uintptr_t fini = 0, array = 0;
        size_t bytes = 0;
        for (size_t j = 0; j < object.dynamic_count && object.dynamic[j].tag; ++j) {
            const auto d = object.dynamic[j];
            if (d.tag == 13)
                fini = pointer(object, d.value);
            if (d.tag == 26)
                array = pointer(object, d.value);
            if (d.tag == 28)
                bytes = d.value;
        }
        require(!(bytes % 8) && bytes <= 65536 && (!bytes || range(object, array, bytes)),
                "finalizer array");
        for (size_t j = bytes / 8; j-- > 0;) {
            const auto target = reinterpret_cast<const uintptr_t*>(array)[j];
            require(range(object, target, 1, 5), "finalizer target");
            reinterpret_cast<void (*)()>(target)();
        }
        if (fini) {
            require(range(object, fini, 1, 5), "finalizer");
            reinterpret_cast<void (*)()>(fini)();
        }
    }
}

}

extern "C" uintptr_t link_image(uintptr_t* stack) {
    auto* cursor = stack + 1 + stack[0] + 1;
    while (*cursor)
        ++cursor;
    ++cursor;
    uintptr_t entry = 0;
    uintptr_t* layout_slot = nullptr;
    auto& main = objects[0];
    object_count = 1;
    for (unsigned i = 0; i < 32 && cursor[0]; ++i, cursor += 2) {
        if (cursor[0] == tunix::tls::auxiliary)
            layout_slot = cursor + 1;
        if (cursor[0] == 3)
            main.phdr = reinterpret_cast<const Phdr*>(cursor[1]);
        if (cursor[0] == 5)
            main.count = cursor[1];
        if (cursor[0] == 9)
            entry = cursor[1];
    }
    require(main.phdr && main.count && main.count <= 32 && entry, "auxiliary vector");
    bool found = false;
    for (unsigned i = 0; i < main.count; ++i)
        if (main.phdr[i].type == 6) {
            require(uintptr_t(main.phdr) >= main.phdr[i].address, "main bias");
            main.base = uintptr_t(main.phdr) - main.phdr[i].address;
            found = true;
        }
    require(found, "PT_PHDR required");
    inspect(main);
    for (unsigned i = 0; i < object_count; ++i) {
        const auto& object = objects[i];
        for (size_t j = 0; j < object.dynamic_count && object.dynamic[j].tag; ++j)
            if (object.dynamic[j].tag == 1)
                needed(string(object, object.dynamic[j].value));
    }
    require(layout_slot && *layout_slot, "TLS auxiliary vector");
    const auto* bootstrap = reinterpret_cast<const tunix::tls::Layout*>(*layout_slot);
    require(tunix::tls::valid(*bootstrap), "bootstrap layout");
    size_t template_bytes = 0;
    for (unsigned i = 0; i < object_count; ++i)
        if (objects[i].tls)
            template_bytes += objects[i].tls->file_bytes;
    const size_t bytes = (sizeof(tunix::tls::Layout) + template_bytes + 4095) & ~size_t(4095);
    auto* layout = static_cast<tunix::tls::Layout*>(
        mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    require(layout != MAP_FAILED, "TLS descriptor allocation");
    layout->version = tunix::tls::version;
    layout->bytes = sizeof(*layout);
    layout->extent = tls_bytes;
    layout->bootstrap = bootstrap->bootstrap;
    layout->bootstrap_bytes = bootstrap->bootstrap_bytes;
    auto template_address = uintptr_t(layout + 1);
    for (unsigned i = 0; i < object_count; ++i) {
        auto& object = objects[i];
        relocate(object, object.rela, object.rela_bytes);
        relocate(object, object.plt, object.plt_bytes);
        if (object.tls) {
            const auto& t = *object.tls;
            layout->modules[layout->count++] = {template_address,
                                                t.file_bytes,
                                                t.memory_bytes - t.file_bytes,
                                                t.alignment ? t.alignment : 1,
                                                object.tls_offset,
                                                i + 1,
                                                0};
            memcpy(reinterpret_cast<void*>(template_address),
                   reinterpret_cast<void*>(pointer(object, t.address)), t.file_bytes);
            template_address += t.file_bytes;
        }
        protect(object);
    }
    require(tunix::tls::valid(*layout), "TLS layout bounds");
    require(!mprotect(layout, bytes, PROT_READ), "TLS descriptor protection");
    tls_layout = layout;
    *layout_slot = uintptr_t(layout);
    size_t bootstrap_templates = 0;
    for (unsigned i = 0; i < bootstrap->count; ++i)
        bootstrap_templates += bootstrap->modules[i].initialized;
    const size_t bootstrap_bytes =
        (sizeof(*bootstrap) + bootstrap_templates + 4095) & ~size_t(4095);
    require(!munmap(const_cast<tunix::tls::Layout*>(bootstrap), bootstrap_bytes),
            "bootstrap descriptor retirement");
    return entry;
}

// The interpreter's early diagnostics precede libc/TLS initialization. Its
// deliberately minimal syscall object always uses checked kernel I/O.
extern "C" bool __tunix_terminal_write(int, const void*, size_t, ssize_t*) {
    return false;
}
extern "C" void __tunix_terminal_reset(int) {}

extern "C" bool __tunix_terminal_read(int, void*, size_t, ssize_t*) {
    return false;
}
