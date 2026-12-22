// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ram_copy.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <sys/mman.h>
#include <unistd.h>

int main() {
    const size_t page = size_t(sysconf(_SC_PAGESIZE));
    auto reserve = [page]() {
        auto* p = static_cast<unsigned char*>(
            mmap(nullptr, page * 3, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        assert(p != MAP_FAILED);
        assert(mprotect(p + page, page, PROT_READ | PROT_WRITE) == 0);
        return p;
    };
    auto* source = reserve();
    auto* destination = reserve();
    for (size_t i = 0; i < page; ++i)
        source[page + i] = static_cast<unsigned char>(i * 37 + 11);
    for (unsigned policy = 0; policy < 4; ++policy) {
        for (size_t length = 0; length <= page; ++length) {
            // End exactly at an inaccessible page: no overread or overwrite.
            memset(destination + page, 0xa5, page);
            auto* out = destination + 2 * page - length;
            auto* in = source + 2 * page - length;
            kernel::x86::copy_ram_policy(out, in, length, policy & 1, policy & 2);
            assert(memcmp(out, in, length) == 0);
            if (length != page)
                assert(out[-1] == 0xa5);
        }
        for (unsigned s = 0; s < 32; ++s)
            for (unsigned d = 0; d < 32; ++d)
                for (size_t length : {size_t(1), size_t(7), size_t(8), size_t(63), size_t(256),
                                      size_t(513), size_t(2048)}) {
                    memset(destination + page, 0xa5, page);
                    kernel::x86::copy_ram_policy(destination + page + d, source + page + s, length,
                                                 policy & 1, policy & 2);
                    assert(memcmp(destination + page + d, source + page + s, length) == 0);
                    if (d)
                        assert(destination[page + d - 1] == 0xa5);
                    assert(destination[page + d + length] == 0xa5);
                }
    }
    assert(munmap(source, page * 3) == 0);
    assert(munmap(destination, page * 3) == 0);
    puts("RAM copy policies: bounds and alignment passed");
}
