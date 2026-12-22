// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <sys/auxv.h>
#include <tunix/cpu_features.h>
#include <tunix/tls_layout.hpp>
#include "../ldso/ifunc.hpp"
#include "../ldso/protection.hpp"

extern "C" {
uint64_t __tunix_cpu_features;
// GNU's x86 Tunix target uses the global guard ABI. This terminator pattern
// also permits boot diagnostics before Fortuna is ready (as in GNU libssp).
uintptr_t __stack_chk_guard = UINT64_C(0xff0a000000000000);

[[noreturn]] void __stack_chk_fail() {
    // No stdio locks or exit handlers on this path.
    _exit(127);
}
}

namespace {
[[noreturn]] void fail_at(unsigned line) {
    char message[] = "early IFUNC failure at 000\n";
    message[22] = '0' + line / 100 % 10;
    message[23] = '0' + line / 10 % 10;
    message[24] = '0' + line % 10;
    register long result asm("rax") = 1;
    asm volatile("syscall"
                 : "+a"(result)
                 : "D"(2L), "S"(message), "d"(sizeof(message) - 1)
                 : "rcx", "r11", "memory");
    _exit(126);
}

#define fail() fail_at(__LINE__)

// No ordinary libc primitive may be called before its IFUNC has been resolved.
void copy_bytes(void* output, const void* input, size_t bytes) {
    auto* d = static_cast<volatile unsigned char*>(output);
    auto* s = static_cast<const volatile unsigned char*>(input);
    while (bytes--)
        *d++ = *s++;
}
}

extern "C" __attribute__((no_stack_protector)) void __tunix_early_start(uintptr_t* stack) {
    using namespace tunix::loader;
    auto* aux = stack + stack[0] + 2;
    while (*aux)
        ++aux;
    uintptr_t encoded = 0;
    Object object{};
    tunix::tls::Layout* tls = nullptr;
    for (++aux; *aux; aux += 2) {
        if (aux[0] == AT_RANDOM && aux[1]) {
            copy_bytes(&__stack_chk_guard, reinterpret_cast<const void*>(aux[1]),
                       sizeof(__stack_chk_guard));
            __stack_chk_guard &= ~uintptr_t(255);
        }
        if (aux[0] == TU_AT_CPU_FEATURES_V1)
            __tunix_cpu_features = aux[1];
        if (aux[0] == TU_AT_STATIC_IFUNC_V1)
            encoded = aux[1];
        if (aux[0] == 3)
            object.phdr = reinterpret_cast<const Phdr*>(aux[1]);
        if (aux[0] == 5)
            object.count = aux[1];
        if (aux[0] == tunix::tls::auxiliary)
            tls = reinterpret_cast<tunix::tls::Layout*>(aux[1]);
    }
    // SDK ports may use GCC's FS-relative protector. Bootstrap and managed
    // TLS must agree across the switch performed by __tunix_thread_startup.
    asm volatile("movq %0, %%fs:0x28" : : "r"(__stack_chk_guard) : "memory");
    if (!encoded)
        return;
    object.base = encoded - 1;
    if (!object.phdr || !valid_program_header_count(object.count))
        fail();
    for (unsigned i = 0; i < object.count; ++i) {
        const auto& p = object.phdr[i];
        if (p.type == 2) {
            if (object.dynamic || p.address > UINTPTR_MAX - object.base ||
                !valid_dynamic_table(object.phdr, object.count, p) ||
                !range(object, object.base + p.address, p.file_bytes))
                fail();
            object.dynamic = reinterpret_cast<const Dynamic*>(object.base + p.address);
            object.dynamic_count = p.file_bytes / sizeof(Dynamic);
        }
        if (p.type == 7)
            object.tls = &p;
    }
    if (!object.dynamic)
        fail();
    bool terminated = false;
    for (size_t i = 0; i < object.dynamic_count; ++i) {
        const auto& d = object.dynamic[i];
        if (!d.tag) {
            terminated = true;
            break;
        }
        if ((d.tag == 7 || d.tag == 23) && d.value > UINTPTR_MAX - object.base)
            fail();
        if (d.tag == 7)
            object.rela = reinterpret_cast<const Rela*>(object.base + d.value);
        if (d.tag == 8)
            object.rela_bytes = d.value;
        if (d.tag == 23)
            object.plt = reinterpret_cast<const Rela*>(object.base + d.value);
        if (d.tag == 2)
            object.plt_bytes = d.value;
    }
    if (!terminated)
        fail();
    for (unsigned table = 0; table < 2; ++table) {
        const auto* entries = table ? object.plt : object.rela;
        const auto bytes = table ? object.plt_bytes : object.rela_bytes;
        if (bytes % sizeof(Rela) || (bytes && !range(object, uintptr_t(entries), bytes)))
            fail();
        for (size_t i = 0; i < bytes / sizeof(Rela); ++i) {
            if (entries[i].info == 8)
                continue; // Already relocated by the kernel.
            IndirectRelocation pending;
            const char* error = nullptr;
            if (!indirect_relative(object, entries[i], pending, error))
                fail();
            const auto value = reinterpret_cast<uintptr_t (*)()>(pending.resolver)();
            if (!range(object, value, 1, 5))
                fail();
            copy_bytes(reinterpret_cast<void*>(pending.target), &value, sizeof(value));
        }
    }
    // The kernel took the provisional TLS snapshot before userspace callbacks.
    // Refresh it so future pthreads inherit relocated IFUNC pointers as well.
    if (object.tls && object.tls->file_bytes) {
        if (!tls || tls->header.version != tunix::tls::version || !tunix::tls::valid(tls->header) ||
            tls->header.count != 1)
            fail();
        const auto bytes = object.tls->file_bytes;
        size_t extent;
        if (!tunix::tls::page_storage(bytes, sizeof(*tls), extent) ||
            mprotect(tls, extent, PROT_READ | PROT_WRITE))
            fail();
        copy_bytes(reinterpret_cast<void*>(tls->modules[0].initializer),
                   reinterpret_cast<void*>(object.base + object.tls->address), bytes);
        if (mprotect(tls, extent, PROT_READ))
            fail();
    }
    const char* error = nullptr;
    if (!seal_relro(object, error))
        fail();
}
