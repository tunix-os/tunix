// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#define TUNIX_LDSO_TEST
#include "../userspace/ldso/main.cpp"
#include "../userspace/ldso/callbacks.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#include <cerrno>

// The interpreter must forward early I/O directly, without application TLS or
// service enrollment. These stand-ins verify that bootstrap routing explicitly.
extern "C" long __tunix_native_read(int fd, void*, size_t n) {
    assert(fd == 17 && n == 9);
    return -TU_EINTR;
}

extern "C" long __tunix_native_write(int fd, const void*, size_t n) {
    assert(fd == 18 && n == 7);
    return 3;
}

template <class F> void rejected(F function) {
    bool failed = false;
    try {
        function();
    } catch (const char*) {
        failed = true;
    }
    assert(failed);
}

int main() {
    // The interpreter retains startup TLS offsets, while new module identities
    // must reach libc's runtime resolver rather than fail in the static table.
    tunix::tls::Layout empty_layout{};
    tls_layout = &empty_layout.header;
    runtime_tls_resolver = +[](const size_t* index) -> void* {
        assert(index[0] == 4097 && index[1] == 8);
        return reinterpret_cast<void*>(0x1234);
    };
    const size_t runtime_index[]{4097, 8};
    assert(__tunix_tls_get_addr(runtime_index) == reinterpret_cast<void*>(0x1234));
    runtime_tls_resolver = nullptr;
    rejected([&] { __tunix_tls_get_addr(runtime_index); });
    tls_layout = nullptr;
    assert(__tunix_service_read(17, nullptr, 9, TU_READ) == -TU_EINTR);
    assert(__tunix_service_write(18, nullptr, 7, TU_WRITE) == 3);
    __tunix_service_reset(-1);
    uint8_t file[128]{};
    const auto put = [&](unsigned offset, uint64_t value, unsigned bytes) {
        for (unsigned i = 0; i < bytes; ++i)
            file[offset + i] = value >> (i * 8);
    };
    put(0, 0x6474e553, 4);
    put(8, 64, 8);
    put(32, 32, 8);
    put(64, 4, 4);
    put(68, 16, 4);
    put(72, 5, 4);
    put(76, 0x00554e47, 4);
    put(80, 0xc0000002, 4);
    put(84, 4, 4);
    put(88, 2, 4);
    assert(tunix::elf::shadow_stack_property(file, sizeof(file), 0, 1, 56));
    // Lazy executable readers must fail closed at every source-I/O boundary.
    for (unsigned failure = 0; failure <= 4; ++failure) {
        unsigned reads = 0;
        const auto valid = tunix::elf::shadow_stack_property_read(
            [&](uint64_t offset, void* output, size_t size) {
                assert(offset <= sizeof(file) && size <= sizeof(file) - offset);
                if (reads++ == failure)
                    return false;
                memcpy(output, file + offset, size);
                return true;
            },
            sizeof(file), 0, 1, 56);
        assert(valid == (failure == 4));
    }
    for (unsigned length = 0; length < 96; ++length)
        assert(!tunix::elf::shadow_stack_property(file, length, 0, 1, 56));
    for (auto offset : {0u, 8u, 32u, 64u, 68u, 72u, 76u, 80u, 84u, 88u}) {
        const auto saved = file[offset];
        file[offset] ^= offset == 88 ? 2 : 0x80;
        assert(!tunix::elf::shadow_stack_property(file, sizeof(file), 0, 1, 56));
        file[offset] = saved;
    }
    alignas(4096) uint8_t bytes[4096]{};
    Phdr headers[] = {{1, 6, 0, 0, 0, 4096, 4096, 4096},
                      {2, 6, 128, 128, 0, 128, 128, 8},
                      {7, 4, 32, 32, 0, 4, 4, 4}};
    auto* dynamic = reinterpret_cast<Dynamic*>(bytes + 128);
    dynamic[0] = {4, 256};
    dynamic[1] = {5, 288};
    dynamic[2] = {6, 320};
    dynamic[3] = {10, 16};
    auto* hash = reinterpret_cast<uint32_t*>(bytes + 256);
    hash[0] = 1;
    hash[1] = 2;
    hash[2] = 1;
    memcpy(bytes + 289, "value", 6);
    auto* symbols = reinterpret_cast<Symbol*>(bytes + 320);
    symbols[1] = {1, 0x11, 0, 1, 64, 8};
    auto fresh = [&] {
        tls_bytes = 0;
        Object object;
        object.base = uintptr_t(bytes);
        object.phdr = headers;
        object.count = 3;
        return object;
    };
    auto object = fresh();
    inspect(object);
    assert(object.symbol_count == 2 && object.tls_offset == 4);
    // A valid GNU chain, its bloom filter and packed relative relocations
    // are all decoded from file-backed metadata, without ELF section headers.
    for (const auto* invalid : {"", ".", "/x", "$ORIGIN/", "$ORIGIN/..", "$ORIGIN//lib",
                                "$ORIGIN:.", "$ORIGIN:", "$ORIGIN/$LIB", "$ORIGIN/./foo"})
        assert(!valid_runpath(invalid));
    assert(valid_runpath("$ORIGIN:${ORIGIN}/private/lib"));
    assert(valid_runpath("$ORIGIN/../lib/example", "/usr/bin/example"));
    assert(!valid_runpath("$ORIGIN/../lib/example", "/usr/share/example"));
    assert(!valid_runpath("$ORIGIN/../lib/example/.."));
    assert(!valid_runpath("$ORIGIN/../lib/"));
    assert(!valid_runpath("$ORIGIN/../lib"));
    size_t prefix = 0;
    assert(origin_prefix("/usr/bin/example", true, prefix) && prefix == 4);
    assert(origin_prefix("/bin/example", true, prefix) && prefix == 0);
    assert(origin_prefix("usr/sbin/example", true, prefix) && prefix == 3);
    {
        const auto saved = dynamic[0];
        dynamic[0] = {0x6ffffef5, 512};
        auto* table = reinterpret_cast<uint32_t*>(bytes + 512);
        table[0] = table[1] = table[2] = 1;
        table[3] = 6;
        const SymbolHash h("value");
        auto* bloom = reinterpret_cast<uint64_t*>(table + 4);
        *bloom = (1ull << (h.gnu & 63)) | (1ull << ((h.gnu >> 6) & 63));
        table[6] = 1;
        table[7] = h.gnu | 1;
        auto gnu = fresh();
        inspect(gnu);
        SymbolTable index;
        const Symbol* match = nullptr;
        assert(gnu.symbol_count == 2 && index.bind(gnu) && index.find(gnu, "value", h, match) &&
               match == symbols + 1);
        table[6] = 2;
        assert(!index.find(gnu, "value", h, match));
        table[6] = 1;
        table[7] = 0;
        gnu = fresh();
        rejected([&] { inspect(gnu); });
        table[7] = h.gnu | 1;
        table[2] = 3;
        rejected([&] { inspect(gnu); });
        dynamic[0] = saved;
    }
    {
        auto* relr = reinterpret_cast<uint64_t*>(bytes + 1024);
        auto* slots = reinterpret_cast<uint64_t*>(bytes + 1152);
        slots[0] = 7;
        relr[0] = 1152;
        relr[1] = 1 | 2 | 8;
        dynamic[4] = {35, 16};
        dynamic[5] = {36, 1024};
        dynamic[6] = {37, 8};
        const char* why = nullptr;
        assert(relocate_packed(object, why) && slots[0] == uintptr_t(bytes) + 7 &&
               slots[1] == uintptr_t(bytes) && !slots[2] && slots[3] == uintptr_t(bytes));
        for (auto invalid : {3u, 1024u, 4096u, 1154u}) {
            relr[0] = invalid;
            assert(!relocate_packed(object, why));
        }
        dynamic[4] = dynamic[5] = dynamic[6] = {};
    }
    // Startup mappings already live until exit, unlike runtime modules.
    dynamic[4] = {0x6ffffffb, 8}; // DT_FLAGS_1, DF_1_NODELETE
    auto startup = fresh();
    inspect(startup);
    auto runtime = fresh();
    size_t runtime_tls = 0;
    const char* reason = nullptr;
    assert(tunix::loader::inspect(runtime, runtime_tls, reason) && nodelete(runtime));
    dynamic[4] = {};
    // Compiler drivers export enough names to exceed the old one-MiB
    // .dynstr cap. Admission follows the containing readable segment.
    {
        auto candidate = fresh();
        headers[0].memory_bytes = 2u << 20;
        dynamic[3].value = headers[0].memory_bytes - dynamic[1].value;
        inspect(candidate);
        ++dynamic[3].value;
        candidate = fresh();
        rejected([&] { inspect(candidate); });
        dynamic[3].value = 16;
        headers[0].memory_bytes = 4096;
    }
    assert(objects.ensure(256) && indices.ensure(1) && initialized.ensure(1));
    object_count = 1;
    objects[0] = object;
    indices[0] = symbol_index(object);
    hash[0] = UINT32_MAX;
    rejected([&] { symbol_index(object); });
    hash[0] = 1;
    hash[2] = 2;
    rejected([&] { resolve(object, 1); });
    hash[2] = 1;
    Rela relocation{448, 8, 12};
    relocate(object, &relocation, sizeof(relocation));
    assert(*reinterpret_cast<uint64_t*>(bytes + 448) == uintptr_t(bytes) + 12);
    relocation.info = (1ull << 32) | 6;
    relocate(object, &relocation, sizeof(relocation));
    assert(*reinterpret_cast<uint64_t*>(bytes + 448) == uintptr_t(bytes) + 64);
    relocation.offset = 4092;
    rejected([&] { relocate(object, &relocation, sizeof(relocation)); });
    relocation.offset = 448;
    relocation.info = (2ull << 32) | 6;
    rejected([&] { relocate(object, &relocation, sizeof(relocation)); });
    relocation.info = (1ull << 32) | 37;
    rejected([&] { relocate(object, &relocation, sizeof(relocation)); });
    symbols[1].section = 0;
    rejected([&] { resolve(object, 1); });
    symbols[1].info = 0x21;
    hash[4] = 1;
    rejected([&] { resolve(object, 1); });
    hash[4] = 0;
    assert(!resolve(object, 1).value); // Unresolved weak symbols resolve to zero.
    symbols[1].section = 1;
    symbols[1].info = 0x16;
    symbols[1].size = 4;
    symbols[1].value = 0;
    relocation.info = (1ull << 32) | 18;
    relocation.addend = 0;
    relocate(object, &relocation, sizeof(relocation));
    assert(*reinterpret_cast<uint64_t*>(bytes + 448) == uint64_t(-4));
    for (unsigned mutation = 0; mutation < 7; ++mutation) {
        auto candidate = fresh();
        const auto saved = dynamic[0];
        const auto saved_header = headers[2];
        switch (mutation) {
        case 0:
            dynamic[0].value = UINT64_MAX;
            break;
        case 1:
            dynamic[0].value = 4092;
            break;
        case 2:
            dynamic[0].tag = 22;
            break; // TEXTREL.
        case 3:
            headers[2].alignment = 3;
            break;
        case 4:
            headers[2].memory_bytes = 2;
            break;
        case 5:
            candidate.count = 1;
            break; // Missing dynamic table.
        case 6:
            dynamic[0].tag = 0x6ffffff0;
            break; // VERSYM cannot replace the symbol hash.
        }
        rejected([&] { inspect(candidate); });
        dynamic[0] = saved;
        headers[2] = saved_header;
    }
    assert(!range(object, UINTPTR_MAX - 3, 8));
    // Recoverable inspection does not publish a partly parsed object or consume
    // static TLS offsets. Exercise the ordinary return path, not exception rescue.
    for (unsigned mutation = 0; mutation < 4; ++mutation) {
        auto candidate = fresh();
        auto saved = headers[1];
        const auto original = candidate;
        const auto tag = dynamic[0];
        if (mutation == 0)
            headers[1].address++;
        if (mutation == 1)
            headers[1].memory_bytes--;
        if (mutation == 2)
            dynamic[0].value++;
        if (mutation == 3)
            dynamic[0].tag = 22;
        size_t extent = 4096;
        const char* reason = nullptr;
        assert(!tunix::loader::inspect(candidate, extent, reason) && reason);
        assert(extent == 4096 && candidate.base == original.base && !candidate.dynamic &&
               !candidate.tls);
        headers[1] = saved;
        dynamic[0] = tag;
    }
    // A real opened source is closed on rejection, with unchanged output and
    // extent. Repeating this catches publication/descriptor leaks on retry.
    char temporary[] = "/tmp/tunix-loader-XXXXXX";
    int source = mkstemp(temporary);
    assert(source >= 0);
    unlink(temporary);
    assert(write(source, bytes, sizeof(bytes)) == sizeof(bytes));
    for (unsigned retry = 0; retry < 64; ++retry) {
        Object output;
        output.base = 123;
        size_t extent = 128;
        const char* reason = nullptr;
        int owned = -1;
        assert(!tunix::loader::load_with_source(
            "broken.so", output, extent, reason, [&](const char* path) {
                assert(!strcmp(path, "/lib/broken.so"));
                owned = dup(source);
                assert(owned >= 0 && lseek(owned, 0, SEEK_SET) == 0);
                return owned;
            }));
        assert(reason && output.base == 123 && extent == 128);
        errno = 0;
        assert(fcntl(owned, F_GETFD) == -1 && errno == EBADF);
    }
    close(source);
    for (int denied : {ENOENT, EACCES}) {
        Object output;
        size_t extent = 0;
        const char* reason = nullptr;
        unsigned attempts = 0;
        assert(!tunix::loader::load_with_source(
            "missing.so", output, extent, reason, [&](const char* path) {
                assert(!strcmp(path, attempts ? "/usr/lib/missing.so" : "/lib/missing.so"));
                errno = attempts++ ? EACCES : denied;
                return -1;
            }));
        assert(attempts == (denied == ENOENT ? 2u : 1u));
    }
    for (bool explicit_path : {false, true}) {
        Object output;
        size_t extent = 0;
        const char* reason = nullptr;
        unsigned attempts = 0;
        assert(!tunix::loader::load_with_source(
            "/usr/lib/editor/module.so", output, extent, reason,
            [&](const char* path) {
                ++attempts;
                assert(!strcmp(path, "/usr/lib/editor/module.so"));
                errno = ENOENT;
                return -1;
            },
            explicit_path));
        assert(attempts == (explicit_path ? 1u : 0u));
    }
    Phdr load_headers[1]{};
    load_headers[0].type = 1;
    load_headers[0].flags = 6;
    load_headers[0].address = 0x3de0;
    load_headers[0].memory_bytes = 0x218;
    Object padded;
    padded.phdr = load_headers;
    padded.count = 1;
    Phdr relro{};
    relro.address = 0x3de0;
    relro.memory_bytes = 0x220;
    assert(tunix::loader::relro_range(padded, relro));
    ++relro.memory_bytes;
    assert(!tunix::loader::relro_range(padded, relro));
    relro.address = UINTPTR_MAX - 8;
    assert(!tunix::loader::relro_range(padded, relro));

    static unsigned callbacks;
    const auto callback = +[] { ++callbacks; };
    uintptr_t functions[9000];
    for (auto& entry : functions)
        entry = uintptr_t(callback);
    Phdr callback_segments[]{
        {1, 4, 0, uintptr_t(functions), 0, sizeof(functions), sizeof(functions), 8},
        {1, 5, 0, uintptr_t(callback), 0, 1, 1, 1},
    };
    const Dynamic callback_tags[]{
        {25, uintptr_t(functions)},
        {27, sizeof(functions)},
        {26, uintptr_t(functions)},
        {28, sizeof(functions)},
        {},
    };
    objects[0] = {
        .phdr = callback_segments, .count = 2, .dynamic = callback_tags, .dynamic_count = 5};
    object_count = 1;
    initialized_count = 0;
    initialize_image();
    assert(callbacks == 9000);
    finish_image();
    assert(callbacks == 18000);
    tunix::loader::Callbacks runtime_calls;
    assert(tunix::loader::callbacks(objects[0], false, runtime_calls) &&
           runtime_calls.count == 9000);
    assert(tunix::loader::callbacks(objects[0], true, runtime_calls) &&
           runtime_calls.count == 9000);

    initialized.reset();
    indices.reset();
    objects.reset();
    puts("ld.so production parser/relocation bounds and TLS tests passed");
}
