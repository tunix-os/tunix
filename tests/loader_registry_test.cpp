// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/ldso/registry.hpp"
#include <cassert>
#include <cstdio>
using tunix::loader::Registry;

// Both startup relocations and dlopen/dlsym use the same checked SysV table.
// Force collisions so a match must follow links past undefined and hidden
// symbols. Treat a corrupt chain as an error, distinct from a normal miss.
static void symbol_index() {
    using namespace tunix::loader;
    uint32_t words[] = {1, 5, 1, 0, 2, 3, 4, 0};
    Phdr load{};
    load.type = 1;
    load.flags = 4;
    load.memory_bytes = sizeof(words);
    const Dynamic dynamic[] = {{4, 0}, {0, 0}};
    Symbol symbols[] = {
        {}, {1, 16, 0, 0, 0, 0}, {1, 16, 2, 1, 0, 0}, {6, 16, 0, 1, 0, 0}, {1, 16, 0, 1, 0, 0}};
    const char strings[] = "\0name\0other";
    Object image{};
    image.base = reinterpret_cast<uintptr_t>(words);
    image.phdr = &load;
    image.count = 1;
    image.dynamic = dynamic;
    image.dynamic_count = 2;
    image.symbols = symbols;
    image.symbol_count = 5;
    image.strings = strings;
    image.string_bytes = sizeof(strings);
    SymbolTable table;
    const Symbol* match;
    const auto lookup = [&](const char* name) {
        return table.find(image, name, SymbolHash(name), match);
    };

    assert(elf_hash("printf") == 0x77905a6);
    assert(table.bind(image));
    assert(lookup("name") && match == &symbols[4]);
    assert(lookup("other") && match == &symbols[3]);
    assert(lookup("missing") && !match);
    words[7] = 1;
    assert(!lookup("missing"));
    words[7] = 5;
    assert(!lookup("missing"));
    words[7] = 0;
    --image.string_bytes;
    assert(!lookup("other"));
    ++image.string_bytes;
    symbols[4].name = sizeof(strings);
    assert(!lookup("name"));
    --load.memory_bytes;
    assert(!table.bind(image) && !lookup("other"));
    ++load.memory_bytes;
    words[0] = 0;
    assert(!table.bind(image));
    words[0] = 1;
    words[1] = 6;
    assert(!table.bind(image));
}

int main() {
    symbol_index();
    Registry r;
    auto library = r.reserve(1), dependency = r.reserve(1);
    assert(library == 0 && dependency == 1 && r.depend(library, dependency));
    assert(r.begin_finalize(2) == -1);
    r.module(dependency).phase = Registry::Phase::initializing;
    assert(r.ready(dependency));
    r.module(library).phase = Registry::Phase::initializing;
    assert(!r.open(library, 2));
    auto recursive = r.open(library, 1);
    assert(recursive && r.ready(library));
    auto h = r.open(library, 2);
    assert(h && h != recursive && r.lookup(h) == library);
    assert(r.close(recursive) && !r.close(recursive));
    assert(r.pin_tls(library) && r.close(h));
    assert(r.begin_finalize(2) == -1);
    const auto identity = r.module(library).identity;
    assert(!r.unpin_tls(library, identity + 1));
    assert(r.unpin_tls(library, identity));
    assert(r.begin_finalize(2) == library);
    assert(!r.open(library, 2) && r.begin_finalize(2) == -1);
    assert(r.retire(library, identity));
    assert(r.begin_finalize(2) == dependency);
    assert(r.retire(dependency, r.module(dependency).identity));
    assert(r.reserve(3) == library && r.module(library).identity != identity);
    assert(r.lookup(h) == -1 && !r.retire(library, identity));
    assert(r.reserve(3) == dependency && r.depend(library, dependency));
    assert(r.depend(dependency, library));
    auto cycle = r.new_mark();
    r.mark(cycle, unsigned(library));
    r.expand(cycle, true);
    assert(r.contains(cycle, unsigned(dependency)));
    Registry full;
    int permanent = full.reserve(1, true);
    full.module(permanent).phase = Registry::Phase::initializing;
    assert(full.ready(permanent));
    constexpr unsigned count = 600;
    uint64_t handles[count];
    for (auto& token : handles)
        assert((token = full.open(permanent, 1)));
    assert(full.module(permanent).references == count);
    for (unsigned i = 0; i < count; ++i) {
        const auto token = handles[(i * 31) % count];
        assert(full.lookup(token) == permanent && full.close(token) && full.lookup(token) == -1);
    }
    assert(!full.module(permanent).references);
    assert(full.begin_finalize(1) == -1);
    const auto reopened = full.open(permanent, 1);
    assert(reopened > handles[count - 1] && full.close(reopened));
    constexpr unsigned libraries = 192;
    for (unsigned i = 1; i != libraries; ++i) {
        assert(full.reserve(1) == int(i) && full.depend(i, i - 1));
        full.module(i).phase = Registry::Phase::initializing;
        assert(full.ready(i));
    }
    auto* cohort = full.begin_retirement(1);
    for (unsigned remaining = libraries - 1; remaining; --remaining) {
        assert(cohort && cohort->slot == remaining && full.by_identity(cohort->identity) == cohort);
        auto* next = cohort->retiring;
        const auto previous = cohort->identity;
        assert(full.retire(remaining, previous) && !full.by_identity(previous));
        cohort = next;
    }
    assert(!cohort);
    r.dispose();
    full.dispose();
    puts("loader registry: 192 modules, dependency order, TLS pins and stale handles passed");
}
