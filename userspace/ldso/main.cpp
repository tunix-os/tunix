// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/cpu_features.h>
#include "../libc/service_dispatch.hpp"
#include <tunix/loader_handoff.hpp>
#include <tunix/loader_object.hpp>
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

#include "load.hpp"
#include "relocation.hpp"
#include "relr.hpp"
#include "symbol_index.hpp"
#include "protection.hpp"

// Native ELF64 interpreter: demand-allocated startup graph, eager relocations and static
// TLS. Runtime loading lives in libc; both use checked staging/relocation helpers.
// No environment search paths or lazy binding.
namespace {
using namespace tunix::loader;

// These are interpreter-private. Keep the published v1 Object layout stable for
// already-installed libc and plugins.
struct SymbolIndex {
    SymbolTable table;
    bool relocation_pending[2]{};
};

template <class T> struct Rows {
    T* data = nullptr;
    size_t bytes = 0;

    bool ensure(size_t count) {
        if (count <= bytes / sizeof(T))
            return true;
        if (count > SIZE_MAX / sizeof(T))
            return false;
        size_t needed;
        if (!tunix::tls::page_storage(count * sizeof(T), 0, needed))
            return false;
        const size_t next = bytes <= SIZE_MAX / 2 && bytes * 2 > needed ? bytes * 2 : needed;
        auto* replacement = static_cast<T*>(
            mmap(nullptr, next, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (replacement == MAP_FAILED)
            return false;
        if (data) {
            memcpy(replacement, data, bytes);
            munmap(data, bytes);
        }
        data = replacement;
        bytes = next;
        return true;
    }

    void reset() {
        if (data)
            munmap(data, bytes);
        data = nullptr;
        bytes = 0;
    }

    T& operator[](size_t i) {
        return data[i];
    }
};

Rows<Object> objects;
Rows<SymbolIndex> indices;
Rows<unsigned> initialized;
unsigned object_count;
size_t tls_bytes;
const tunix::tls::LayoutHeader* tls_layout;
// Startup objects remain mapped for the process lifetime. Their libc resolver
// handles runtime module identities after the fixed startup-layout fast path.
void* (*runtime_tls_resolver)(const size_t*);
unsigned initialized_count;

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
    const char* error = nullptr;
    const bool okay =
        tunix::loader::inspect(object, tls_bytes, error, tunix::loader::LoadPhase::startup);
    require(okay, error);
}

void needed(const char* name, Search search = {}) {
    for (unsigned i = 1; i < object_count; ++i)
        if (equal(name, dependency_name(objects[i])))
            return;
    size_t bytes;
    require(handoff_size(size_t(object_count) + 1, bytes) &&
                objects.ensure(size_t(object_count) + 1),
            "dependency storage");
    const char* error = nullptr;
    Object object;
    const bool okay = tunix::loader::load(name, object, tls_bytes, error, false,
                                          tunix::loader::LoadPhase::startup, search);
    require(okay, error);
    objects[object_count++] = object;
}

extern "C" void* __tunix_tls_get_addr(const size_t* index) {
    require(tls_layout, "TLS layout");
    uintptr_t tp;
    asm volatile("mov %%fs:0,%0" : "=r"(tp));
    if (const auto* module = tunix::tls::find(*tls_layout, index[0])) {
        require(index[1] < module->initialized + module->zero, "TLS offset");
        return reinterpret_cast<void*>(tp - module->offset + index[1]);
    }
    if (runtime_tls_resolver)
        return runtime_tls_resolver(index);
    fail("TLS module");
}

struct Definition {
    Object* object;
    const Symbol* symbol;
    uintptr_t value;
};

SymbolIndex symbol_index(const Object& object) {
    SymbolIndex index{};
    require(index.table.bind(object), "symbol hash table");
    return index;
}

Definition resolve(Object& source, unsigned index, uint64_t id = 0) {
    require(index < source.symbol_count, "symbol index");
    const auto& requested = source.symbols[index];
    if (requested.section && ((requested.info >> 4) == 0 || (requested.other & 3)))
        return {&source, &requested,
                requested.section == 0xfff1 ? requested.value : pointer(source, requested.value)};
    const auto* name = string(source, requested.name);
    if (equal(name, "__tls_get_addr"))
        return {nullptr, nullptr, uintptr_t(__tunix_tls_get_addr)};
    const SymbolHash hash(name);
    const char* version = nullptr;
    if (id)
        require(indices[id - 1].table.versions.version(source, index, version),
                "symbol version index");
    for (unsigned i = 0; i < object_count; ++i) {
        auto& object = objects[i];
        const Symbol* found;
        require(indices[i].table.find(object, name, hash, found, version), "symbol hash chain");
        if (found)
            return {&object, found,
                    found->section == 0xfff1 ? found->value : pointer(object, found->value)};
    }
    require((requested.info >> 4) == 2, "unresolved symbol");
    return {};
}

void relocate(Object& object, const Rela* entries, size_t bytes, bool indirect = false,
              bool* pending = nullptr) {
    const char* error = nullptr;
    // Local fixture objects may be copies; identify startup modules by base.
    uint64_t id = 0;
    for (unsigned i = 0; i < object_count; ++i)
        if (objects[i].base == object.base)
            id = i + 1;
    const bool okay = tunix::loader::relocate(
        object, entries, bytes, id, true,
        [&](unsigned index, tunix::loader::Definition& out, const char*& reason) {
            const auto found = resolve(object, index, id);
            if (!found.object) {
                out.value = found.value;
                return true;
            }
            if (!tunix::loader::definition(*found.object, *found.symbol,
                                           found.object - objects.data + 1, true, out)) {
                reason = "symbol definition bounds";
                return false;
            }
            return true;
        },
        error, indirect,
        [&](uintptr_t resolver, uintptr_t& result, const char*& why) {
            bool executable = false;
            for (unsigned i = 0; i < object_count; ++i)
                executable |= range(objects[i], resolver, 1, 5);
            if (!executable) {
                why = "IFUNC resolver bounds";
                return false;
            }
            result = reinterpret_cast<uintptr_t (*)()>(resolver)();
            for (unsigned i = 0; i < object_count; ++i)
                if (range(objects[i], result, 1, 5))
                    return true;
            why = "IFUNC implementation bounds";
            return false;
        },
        pending);
    require(okay, error);
}

void protect(Object& object) {
    const char* error = nullptr;
    const bool okay = tunix::loader::seal_relro(object, error);
    require(okay, error);
}

void initialize_object(unsigned index) {
    auto& object = objects[index];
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
    require(!(bytes % sizeof(uintptr_t)) &&
                (!bytes || (!(array % alignof(uintptr_t)) && range(object, array, bytes))),
            "initializer array");
    if (init) {
        require(range(object, init, 1, 5), "initializer");
        reinterpret_cast<void (*)()>(init)();
    }
    for (size_t j = 0; j < bytes / sizeof(uintptr_t); ++j) {
        const auto function = reinterpret_cast<const uintptr_t*>(array)[j];
        require(range(object, function, 1, 5), "initializer target");
        reinterpret_cast<void (*)()>(function)();
    }

    object.initialization = 2;
    initialized[initialized_count++] = index;
}

extern "C" void initialize_image() {
    if (objects[0].initialization == 2)
        return;

    // The native call and shadow stacks do not grow with dependency depth.
    struct Frame {
        size_t next;
        unsigned object;
    };

    Rows<Frame> traversal;
    require(traversal.ensure(object_count), "initializer traversal storage");
    traversal[0] = {0, 0};
    objects[0].initialization = 1;
    unsigned depth = 1;
    while (depth) {
        auto& frame = traversal[depth - 1];
        const auto& object = objects[frame.object];
        if (frame.next == object.dynamic_count || !object.dynamic[frame.next].tag) {
            initialize_object(frame.object);
            --depth;
            continue;
        }
        const auto& entry = object.dynamic[frame.next++];
        if (entry.tag != 1)
            continue;
        const auto* name = string(object, entry.value);
        for (unsigned i = 1; i < object_count; ++i) {
            auto& child = objects[i];
            if (!equal(name, dependency_name(child)))
                continue;
            require(child.initialization != 1, "cyclic dependency graph");
            if (!child.initialization) {
                child.initialization = 1;
                traversal[depth++] = {0, i};
            }
            break;
        }
    }
    traversal.reset();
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
        require(!(bytes % sizeof(uintptr_t)) &&
                    (!bytes || (!(array % alignof(uintptr_t)) && range(object, array, bytes))),
                "finalizer array");
        for (size_t j = bytes / sizeof(uintptr_t); j-- > 0;) {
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
    uint64_t cpu_features = 0;
    Search search;
    uintptr_t* layout_slot = nullptr;
    uintptr_t* loader_slot = nullptr;
    require(objects.ensure(1), "main ELF record allocation");
    auto& main = objects[0];
    main = {};
    object_count = 1;
    for (unsigned i = 0; i < 32 && cursor[0]; ++i, cursor += 2) {
        if (cursor[0] == 23)
            search.secure = cursor[1] != 0;
        if (cursor[0] == 31)
            search.executable = reinterpret_cast<const char*>(cursor[1]);
        if (cursor[0] == TU_AT_CPU_FEATURES_V1)
            cpu_features = cursor[1];
        if (cursor[0] == tunix::loader::auxiliary)
            loader_slot = cursor + 1;
        if (cursor[0] == tunix::tls::auxiliary)
            layout_slot = cursor + 1;
        if (cursor[0] == 3)
            main.phdr = reinterpret_cast<const Phdr*>(cursor[1]);
        if (cursor[0] == 5)
            main.count = cursor[1];
        if (cursor[0] == 9)
            entry = cursor[1];
    }
    require(main.phdr && valid_program_header_count(main.count) && entry, "auxiliary vector");
    bool found = false;
    for (unsigned i = 0; i < main.count; ++i)
        if (main.phdr[i].type == 6) {
            require(uintptr_t(main.phdr) >= main.phdr[i].address, "main bias");
            main.base = uintptr_t(main.phdr) - main.phdr[i].address;
            found = true;
        }
    require(found, "PT_PHDR required");
    inspect(main);
    const char* paths;
    require(runpath(main, search.secure, paths), "unsupported main RUNPATH");
    for (unsigned i = 0; i < object_count; ++i) {
        const auto object = objects[i]; // needed() can move the record array.
        search.parent = &object;
        for (size_t j = 0; j < object.dynamic_count && object.dynamic[j].tag; ++j)
            if (object.dynamic[j].tag == 1)
                needed(string(object, object.dynamic[j].value), search);
    }
    require(layout_slot && *layout_slot, "TLS auxiliary vector");
    const auto* bootstrap = reinterpret_cast<const tunix::tls::Layout*>(*layout_slot);
    require(bootstrap->header.version == tunix::tls::version &&
                tunix::tls::valid(bootstrap->header),
            "bootstrap layout");
    size_t template_bytes = 0, module_count = 0;
    bool sized_tls = false;
    for (unsigned i = 0; i < object_count; ++i)
        if (objects[i].tls) {
            require(objects[i].tls->file_bytes <= SIZE_MAX - template_bytes,
                    "TLS templates overflow");
            template_bytes += objects[i].tls->file_bytes;
            ++module_count;
            sized_tls |= i >= tunix::tls::legacy_modules;
        }
    size_t bytes, descriptor_bytes = sizeof(tunix::tls::Layout);
    require((!sized_tls || tunix::tls::descriptor_size(module_count, descriptor_bytes)) &&
                tunix::tls::page_storage(template_bytes, descriptor_bytes, bytes),
            "TLS descriptor extent");
    auto* layout = static_cast<tunix::tls::LayoutHeader*>(
        mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    require(layout != MAP_FAILED, "TLS descriptor allocation");
    *layout = {sized_tls ? tunix::tls::sized_version : tunix::tls::version,
               uint32_t(descriptor_bytes),
               0,
               0,
               tls_bytes,
               bootstrap->header.bootstrap,
               bootstrap->header.bootstrap_bytes};
    auto* modules = const_cast<tunix::tls::Module*>(tunix::tls::modules(*layout));
    auto template_address = uintptr_t(layout) + descriptor_bytes;
    require(indices.ensure(object_count) && initialized.ensure(object_count),
            "startup graph scratch");
    for (unsigned i = 0; i < object_count; ++i)
        indices[i] = symbol_index(objects[i]);
    for (unsigned i = 0; i < object_count; ++i) {
        auto& object = objects[i];
        const char* packed_error = nullptr;
        require(indices[i].table.versions.satisfied(object,
                                                    [](const char* file) -> const Object* {
                                                        for (unsigned j = 1; j < object_count; ++j)
                                                            if (equal(file,
                                                                      dependency_name(objects[j])))
                                                                return &objects[j];
                                                        return nullptr;
                                                    }),
                "missing dependency version");
        if (!relocate_packed(object, packed_error))
            fail(packed_error);
        relocate(object, object.rela, object.rela_bytes, false, &indices[i].relocation_pending[0]);
        relocate(object, object.plt, object.plt_bytes, false, &indices[i].relocation_pending[1]);
    }
    // Publish the reserved libc capability word after ordinary relocations,
    // before IFUNC executes. It is independent of TLS/constructor startup.
    const SymbolHash cpu_name("__tunix_cpu_features"), tls_name("__tls_get_addr");
    for (unsigned i = 0; i < object_count; ++i) {
        const auto& object = objects[i];
        const auto& table = indices[i].table;
        const Symbol* symbol;
        require(table.find(object, "__tunix_cpu_features", cpu_name, symbol), "CPU symbol chain");
        if (symbol) {
            const auto address = pointer(object, symbol->value);
            require(symbol->size == sizeof(cpu_features) && range(object, address, 8, 6),
                    "CPU capability symbol");
            memcpy(reinterpret_cast<void*>(address), &cpu_features, sizeof(cpu_features));
        }
        if (runtime_tls_resolver)
            continue;
        require(table.find(object, "__tls_get_addr", tls_name, symbol), "TLS resolver chain");
        if (symbol && (symbol->info & 15) == 2) {
            const auto address = pointer(object, symbol->value);
            require(range(object, address, 1, 5), "runtime TLS resolver");
            runtime_tls_resolver = reinterpret_cast<void* (*)(const size_t*)>(address);
        }
    }
    for (unsigned i = 0; i < object_count; ++i) {
        const char* why = nullptr;
        // Evaluate the protection operation before reading its output.
        if (!tunix::loader::protect_segments(objects[i], why))
            fail(why);
    }
    for (unsigned i = 0; i < object_count; ++i) {
        auto& object = objects[i];
        if (indices[i].relocation_pending[0])
            relocate(object, object.rela, object.rela_bytes, true);
        if (indices[i].relocation_pending[1])
            relocate(object, object.plt, object.plt_bytes, true);
    }
    for (unsigned i = 0; i < object_count; ++i) {
        auto& object = objects[i];
        if (object.tls) {
            const auto& t = *object.tls;
            modules[layout->count++] = {template_address,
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
    for (unsigned i = 0; i < bootstrap->header.count; ++i)
        bootstrap_templates += bootstrap->modules[i].initialized;
    size_t bootstrap_bytes;
    require(tunix::tls::page_storage(bootstrap_templates, sizeof(*bootstrap), bootstrap_bytes),
            "bootstrap descriptor extent");
    require(!munmap(const_cast<tunix::tls::Layout*>(bootstrap), bootstrap_bytes),
            "bootstrap descriptor retirement");
    require(loader_slot, "loader handoff slot");
    const bool sized_graph = object_count > startup_capacity;
    size_t graph_extent = sizeof(Handoff), graph_bytes;
    require((!sized_graph || handoff_size(object_count, graph_extent)) &&
                tunix::tls::page_storage(graph_extent, 0, graph_bytes),
            "loader handoff extent");
    auto* graph = static_cast<HandoffHeader*>(
        mmap(nullptr, graph_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    require(graph != MAP_FAILED, "loader handoff allocation");
    *graph = {sized_graph ? sized_handoff : 1, uint32_t(graph_extent), object_count, 0};
    memcpy(graph + 1, objects.data, object_count * sizeof(Object));
    require(!mprotect(graph, graph_bytes, PROT_READ), "loader handoff protection");
    *loader_slot = uintptr_t(graph);
    indices.reset();
    return entry;
}

// The interpreter's early diagnostics precede libc/TLS initialization. Its
// deliberately minimal syscall object always uses checked kernel I/O.
extern "C" long __tunix_service_write(int fd, const void* p, size_t n, long) {
    return __tunix_native_write(fd, p, n);
}

extern "C" void __tunix_service_reset(int) {}

extern "C" long __tunix_service_read(int fd, void* p, size_t n, long) {
    return __tunix_native_read(fd, p, n);
}
