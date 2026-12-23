// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/compression.hpp>
#include <lz4.h>
#if !__STDC_HOSTED__
#include <kernel/cpu.hpp>
#include <kernel/preempt.hpp>
#endif

namespace kernel::vm::compressed {
static_assert(sizeof(Scratch::state) >= sizeof(LZ4_stream_t));

namespace {
extern "C" bool x86_page_pattern(const uint8_t* first, const uint8_t* end, uint64_t pattern);

uint64_t word(const uint8_t* p) {
    uint64_t value;
    __builtin_memcpy(&value, p, sizeof(value));
    return value;
}

bool matches(const uint8_t* p, const uint8_t* end, uint64_t pattern) {
    for (; p < end; p += 32) {
        if ((word(p) ^ pattern) | (word(p + 8) ^ pattern) | (word(p + 16) ^ pattern) |
            (word(p + 24) ^ pattern))
            return false;
    }
    return true;
}
}

bool detail::repeated_page(const uint8_t* page, uint64_t pattern) {
    // Most ordinary pages differ within a few words. Avoid borrowing SIMD
    // registers until the first eighth has passed the cheap early exits.
    constexpr size_t prefix = page_bytes / 8;
    static_assert(prefix % 32 == 0 && (page_bytes - prefix) % 128 == 0);
    const auto* rest = page + prefix;
    const auto* end = page + page_bytes;
    if (word(page + 8) != pattern || !matches(page, rest, pattern))
        return false;
#if __STDC_HOSTED__
    if (!__builtin_cpu_supports("sse4.1"))
#else
    // SSE4.1 is mandatory after CPU admission. Keep interrupt and deferred
    // contexts GPR-only even if they gain a caller in the future.
    preempt::Guard guard;
    const auto& cpu = x86::current_cpu();
    if (cpu.interrupt_depth || cpu.draining_work)
#endif
        return matches(rest, end, pattern);
    return x86_page_pattern(rest, end, pattern);
}

Handle* compress(Scratch& scratch, const void* input, size_t min_saving, Failure* failure) {
    if (failure)
        *failure = Failure::resources;
    if (!input || min_saving >= page_bytes)
        return nullptr;
    const auto* source = static_cast<const uint8_t*>(input);
    const auto pattern = word(source);
    if (detail::repeated_page(source, pattern))
        return detail::store(Codec::repeated_word, &pattern, sizeof(pattern), min_saving, failure);
    const auto bytes = LZ4_compress_fast_extState(scratch.state, static_cast<const char*>(input),
                                                  reinterpret_cast<char*>(scratch.encoded),
                                                  page_bytes, int(page_bytes - min_saving), 1);
    // The store records poor-savings rejections, including bounded-output failure.
    return detail::store(Codec::lz4, scratch.encoded, bytes > 0 ? size_t(bytes) : page_bytes,
                         min_saving, failure);
}

bool restore(const Handle& handle, DecodeScratch& scratch, void* output) {
    Codec codec;
    size_t bytes;
    if (!output ||
        !detail::snapshot(handle, scratch.encoded, sizeof(scratch.encoded), codec, bytes))
        return false;
    if (codec == Codec::repeated_word) {
        if (bytes != sizeof(uint64_t))
            return false;
        size_t words = page_bytes / sizeof(uint64_t);
        asm volatile("rep stosq"
                     : "+D"(output), "+c"(words)
                     : "a"(word(scratch.encoded))
                     : "memory");
        return true;
    }
    return codec == Codec::lz4 &&
           LZ4_decompress_safe(reinterpret_cast<const char*>(scratch.encoded),
                               static_cast<char*>(output), int(bytes),
                               page_bytes) == int(page_bytes);
}
}
