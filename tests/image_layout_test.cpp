// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/image_layout.hpp>
#include <cassert>
#include <cstdio>
#include <initializer_list>

int main() {
    using namespace tunix::loader;
    Elf elf{};
    const uint8_t ident[]{0x7f, 'E', 'L', 'F', 2, 1, 1};
    for (unsigned i = 0; i < sizeof(ident); ++i)
        elf.ident[i] = ident[i];
    elf.type = 3;
    elf.machine = 62;
    elf.version = 1;
    elf.ehsize = sizeof(Elf);
    elf.phentsize = sizeof(Phdr);
    elf.phoff = 64;
    elf.phnum = 3;
    Phdr headers[]{
        {1, 5, 0, 0, 0, 4096, 4096, 4096},
        {1, 6, 8192 + 123, 16384 + 123, 0, 4096, 8192, 4096},
        {1, 6, 0, 32768, 0, 0, 4096, 4096},
    };
    ImageLayout layout;
    assert(image_layout(elf, headers, 16384, layout) && layout.bytes == 36864);
    headers[1].alignment = 8192;
    assert(image_layout(elf, headers, 16384, layout) && layout.alignment == 8192);
    headers[1].alignment = 4096;
    // Linkers may assign a congruent offset past EOF to an aligned BSS segment.
    headers[2].offset = 32768;
    assert(image_layout(elf, headers, 16384, layout));
    headers[2].offset = 0;
    // A large zero-fill or sparse library extent consumes VA, not image RAM.
    headers[2].address = 1ull << 32;
    assert(image_layout(elf, headers, 16384, layout) && layout.bytes == (1ull << 32) + 4096);
    headers[2].address = 32768;
    assert(!image_header(elf, 64));
    assert(!image_layout(elf, nullptr, 16384, layout));
    for (unsigned change = 0; change < 10; ++change) {
        auto broken = headers[1];
        switch (change) {
        case 0:
            headers[1].file_bytes = 8193;
            break;
        case 1:
            headers[1].memory_bytes = UINT64_MAX;
            break;
        case 2:
            headers[1].address = ImageLayout::maximum;
            break;
        case 3:
            headers[1].flags = 7;
            break;
        case 4:
            headers[1].flags = 2;
            break;
        case 5:
            ++headers[1].offset;
            break;
        case 6:
            headers[1].alignment = 16384;
            break;
        case 7:
            headers[1].alignment = 3;
            break;
        case 8:
            headers[1].address = 123;
            break;
        case 9:
            headers[1].file_bytes = 16384;
            break;
        }
        layout.bytes = 55;
        assert(!image_layout(elf, headers, 16384, layout) && layout.bytes == 55);
        headers[1] = broken;
    }
    elf.phnum = 0;
    assert(!image_layout(elf, headers, 16384, layout));
    elf.phnum = 3;
    headers[0].memory_bytes = headers[0].file_bytes = 0;
    headers[1].memory_bytes = headers[1].file_bytes = 0;
    headers[2].memory_bytes = 0;
    assert(!image_layout(elf, headers, 16384, layout));

    constexpr unsigned max_headers = program_header_bytes_limit / sizeof(Phdr);
    elf.phnum = max_headers;
    assert(image_header(elf, elf.phoff + max_headers * sizeof(Phdr)));
    elf.phnum = max_headers + 1;
    assert(!image_header(elf, elf.phoff + (max_headers + 1) * sizeof(Phdr)));
    Phdr many[40]{};
    elf.phnum = sizeof(many) / sizeof(*many);
    for (unsigned i = 0; i < elf.phnum; ++i)
        many[i] = {1, 4, 0, i * 8192u, 0, 0, 4096, 4096};
    assert(image_layout(elf, many, 4096, layout) && layout.bytes == 39 * 8192 + 4096);
    puts("native image geometry, holes, zero-file segments and overflow tests passed");
}
