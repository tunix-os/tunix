// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <cassert>
#include <cstdio>
#include "../userspace/ldso/ifunc.hpp"
#include "../userspace/ldso/relocation.hpp"

int main() {
    using namespace tunix::loader;
    Phdr phdr[]{{1, 5, 0, 0, 0, 4096, 4096, 4096}, {1, 6, 0, 8192, 0, 4096, 4096, 4096}};
    Object object{};
    object.base = 0x100000;
    object.phdr = phdr;
    object.count = 2;
    IndirectRelocation output{};
    const char* error = nullptr;
    const Rela valid{8192, 37, 64};
    assert(indirect_relative(object, valid, output, error));
    assert(output.target == 0x102000 && output.resolver == 0x100040 && !error);
    auto reject = [&](Rela bad) {
        output = {123, 456};
        assert(!indirect_relative(object, bad, output, error) && error);
        assert(output.target == 123 && output.resolver == 456);
    };
    reject({8192, (uint64_t(1) << 32) | 37, 64});
    reject({8192, 8, 64});
    reject({8192, 37, -1});
    reject({8192, 37, 4096}); // Executable-segment boundary / hole.
    reject({8192, 37, 8192}); // Writable data cannot be a resolver.
    reject({4096, 37, 64});
    reject({12285, 37, 64}); // The complete pointer must fit.
    reject({UINTPTR_MAX, 37, 64});
    phdr[1].flags = 7;
    reject(valid);
    phdr[1].flags = 6;
    phdr[0].flags = 7;
    reject(valid);
    // Production two-phase relocation: callbacks observe ordinary relocations,
    // and failed resolution never publishes a partial implementation pointer.
    alignas(4096) unsigned char image[12288]{};
    object.base = uintptr_t(image);
    phdr[0].flags = 5;
    auto* slots = reinterpret_cast<uintptr_t*>(image + 8192);
    const Rela relocations[]{{8192, 8, 128}, {8200, 37, 64}, {8208, (uint64_t(1) << 32) | 7, 0}};
    const auto resolve = [&](unsigned index, Definition& result, const char*&) {
        assert(index == 1);
        result = {};
        result.value = object.base + 64;
        result.indirect = true;
        return true;
    };
    unsigned calls = 0;
    const auto invoke = [&](uintptr_t resolver, uintptr_t& value, const char*&) {
        ++calls;
        assert(resolver == object.base + 64 && slots[0] == object.base + 128);
        value = object.base + 256;
        return true;
    };
    bool pending = false;
    assert(relocate(object, relocations, sizeof(Rela), 0, false, resolve, error, false, invoke,
                    &pending));
    assert(!pending);
    assert(relocate(object, relocations, sizeof(relocations), 0, false, resolve, error, false,
                    invoke, &pending));
    assert(pending);
    assert(calls == 0 && !slots[1] && !slots[2]);
    assert(
        relocate(object, relocations, sizeof(relocations), 0, false, resolve, error, true, invoke));
    assert(calls == 2 && slots[1] == object.base + 256 && slots[2] == slots[1]);
    slots[1] = 777;
    assert(!relocate(object, relocations + 1, sizeof(Rela), 0, false, resolve, error, true));
    assert(slots[1] == 777 && error);
    Symbol bad{};
    bad.info = 10;
    bad.section = 1;
    bad.value = UINTPTR_MAX;
    Definition result;
    assert(!definition(object, bad, 0, false, result));
    puts("PASS: deferred IRELATIVE encoding, permissions, bounds and transactional output");
}
