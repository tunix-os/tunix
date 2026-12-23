// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/compression.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <thread>
#include <vector>
#include <atomic>
#include <dlfcn.h>

using namespace kernel::vm::compressed;

static void balanced() {
    const auto s = stats();
    assert(!s.charged_bytes && !s.metadata_bytes && !s.entries && !s.encoded_bytes &&
           !s.repeated_entries);
}

static void data(unsigned seed, uint8_t* page) {
    // Heap-like data with a nonrepeating prefix, not just same-word special cases.
    std::mt19937 random(seed);
    for (unsigned i = 0; i < page_bytes; ++i)
        page[i] = i < 1100 ? uint8_t(random()) : uint8_t((i + seed) % 13);
}

int main() {
    auto scratch = std::make_unique<Scratch>();
    uint8_t page[page_bytes], output[page_bytes], wire[page_bytes];
    configure(64u << 20);
    void* library = dlopen("liblz4.so.1", RTLD_NOW | RTLD_LOCAL);
    assert(library);
    auto decode = reinterpret_cast<int (*)(const char*, char*, int, int)>(
        dlsym(library, "LZ4_decompress_safe"));
    auto encode = reinterpret_cast<int (*)(const char*, char*, int, int)>(
        dlsym(library, "LZ4_compress_default"));
    assert(decode && encode);
    for (unsigned seed = 0; seed < 100; ++seed) {
        data(seed, page);
        auto* handle = compress(*scratch, page);
        assert(handle && restore(*handle, *scratch, output) && !memcmp(page, output, page_bytes));
        Codec codec;
        size_t bytes;
        assert(detail::snapshot(*handle, wire, sizeof(wire), codec, bytes) && codec == Codec::lz4);
        assert(decode(reinterpret_cast<const char*>(wire), reinterpret_cast<char*>(output),
                      int(bytes), page_bytes) == page_bytes &&
               !memcmp(page, output, page_bytes));
        release(handle);
        const auto size = encode(reinterpret_cast<const char*>(page), reinterpret_cast<char*>(wire),
                                 page_bytes, page_bytes);
        assert(size > 0);
        handle = detail::store(Codec::lz4, wire, size_t(size), 512);
        assert(handle && restore(*handle, *scratch, output) && !memcmp(page, output, page_bytes));
        release(handle);
    }
    dlclose(library);
    balanced();
    for (uint64_t pattern : {uint64_t(0), UINT64_MAX, UINT64_C(0x123456789abcdef0)}) {
        for (size_t i = 0; i < page_bytes; i += 8)
            memcpy(page + i, &pattern, 8);
        auto* handle = compress(*scratch, page);
        assert(handle && stats().repeated_entries == 1 && !stats().encoded_bytes);
        assert(restore(*handle, *scratch, output) && !memcmp(page, output, page_bytes));
        retain(handle);
        release(handle);
        assert(restore(*handle, *scratch, output));
        release(handle);
    }
    balanced();
    // Check unaligned inputs and a single mismatch in every byte, including
    // each end of the scalar prefix and each early exit of the vector loop.
    uint8_t padded[page_bytes + 2], restored[page_bytes + 2];
    memcpy(padded + 1, page, page_bytes);
    constexpr uint64_t pattern = UINT64_C(0x123456789abcdef0);
    assert(detail::repeated_page(padded + 1, pattern));
    for (size_t offset = 1; offset <= page_bytes; ++offset) {
        padded[offset] ^= 0x80;
        assert(!detail::repeated_page(padded + 1, pattern));
        padded[offset] ^= 0x80;
    }
    auto* repeated = compress(*scratch, padded + 1);
    memset(restored, 0x5a, sizeof(restored));
    assert(repeated && restore(*repeated, *scratch, restored + 1));
    assert(restored[0] == 0x5a && restored[page_bytes + 1] == 0x5a);
    assert(!memcmp(page, restored + 1, page_bytes));
    release(repeated);
    balanced();
    std::mt19937 random(42);
    for (auto& byte : page)
        byte = uint8_t(random());
    assert(!compress(*scratch, page));
    balanced();
    data(44, page);
    for (size_t budget = 0; budget < 3; ++budget) {
        test_allocations(budget);
        auto* handle = compress(*scratch, page);
        test_allocations(SIZE_MAX);
        if (budget < 2)
            assert(!handle);
        else
            assert(handle && restore(*handle, *scratch, output));
        release(handle);
        balanced();
    }
    configure(0);
    assert(!compress(*scratch, page));
    balanced();
    configure(64u << 20);
    uint8_t invalid = 0xff;
    auto* bad = detail::store(Codec::lz4, &invalid, 1, 512);
    assert(bad && !restore(*bad, *scratch, output));
    release(bad);
    balanced();

    std::vector<Handle*> handles;
    for (unsigned i = 0; i < 512; ++i) {
        data(i + 1000, page);
        handles.push_back(compress(*scratch, page));
        assert(handles.back());
    }
    assert(stats().charged_bytes < handles.size() * page_bytes);
    for (unsigned i = 0; i < handles.size(); ++i)
        if ((i / 8) % 2 == 0) {
            release(handles[i]);
            handles[i] = nullptr;
        }
    const auto fragmented = stats().charged_bytes;
    assert(compact(4096) && stats().charged_bytes < fragmented);
    configure(0); // Shrinking admission cannot discard an existing authoritative copy.
    for (unsigned i = 0; i < handles.size(); ++i)
        if (handles[i]) {
            data(i + 1000, page);
            assert(restore(*handles[i], *scratch, output) && !memcmp(page, output, page_bytes));
        }
    std::atomic<bool> stop = false;
    std::thread compactor([&] {
        while (!stop.load())
            compact(32);
    });
    std::vector<std::thread> readers;
    for (unsigned t = 0; t < 4; ++t)
        readers.emplace_back([&] {
            auto local = std::make_unique<Scratch>();
            uint8_t expected[page_bytes], restored[page_bytes];
            for (unsigned round = 0; round < 8; ++round)
                for (unsigned i = 0; i < handles.size(); ++i)
                    if (handles[i]) {
                        data(i + 1000, expected);
                        retain(handles[i]);
                        assert(restore(*handles[i], *local, restored) &&
                               !memcmp(expected, restored, page_bytes));
                        release(handles[i]);
                    }
        });
    for (auto& reader : readers)
        reader.join();
    stop = true;
    compactor.join();
    for (auto* handle : handles)
        release(handle);
    balanced();
    configure(64u << 20);
    readers.clear();
    for (unsigned t = 0; t < 8; ++t)
        readers.emplace_back([t] {
            auto local = std::make_unique<Scratch>();
            uint8_t expected[page_bytes], restored[page_bytes];
            for (unsigned i = 0; i < 200; ++i) {
                data(t * 1000 + i, expected);
                auto* handle = compress(*local, expected);
                assert(handle && restore(*handle, *local, restored) &&
                       !memcmp(expected, restored, page_bytes));
                release(handle);
            }
        });
    for (auto& reader : readers)
        reader.join();
    balanced();
    puts(
        "PASS: compressed store interoperability, patterns, OOM, caps, compaction and concurrency");
}
