// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/compression.hpp>
#include <lz4.h>

namespace kernel::vm::compressed {
static_assert(sizeof(Scratch::state) >= sizeof(LZ4_stream_t));

Handle* compress(Scratch& scratch, const void* input, size_t min_saving, Failure* failure) {
    if (failure)
        *failure = Failure::resources;
    if (!input || min_saving >= page_bytes)
        return nullptr;
    const auto* source = static_cast<const uint8_t*>(input);
    uint64_t pattern;
    __builtin_memcpy(&pattern, source, sizeof(pattern));
    bool repeated = true;
    for (size_t i = sizeof(pattern); i < page_bytes; i += sizeof(pattern)) {
        uint64_t value;
        __builtin_memcpy(&value, source + i, sizeof(value));
        if (value != pattern) {
            repeated = false;
            break;
        }
    }
    if (repeated)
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
        for (size_t i = 0; i < page_bytes; i += sizeof(uint64_t))
            __builtin_memcpy(static_cast<uint8_t*>(output) + i, scratch.encoded, sizeof(uint64_t));
        return true;
    }
    return codec == Codec::lz4 &&
           LZ4_decompress_safe(reinterpret_cast<const char*>(scratch.encoded),
                               static_cast<char*>(output), int(bytes),
                               page_bytes) == int(page_bytes);
}
}
