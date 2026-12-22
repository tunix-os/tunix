// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_range.hpp>

namespace kernel::block {
ReadSpan ReadDestination::linear(const ReadSpan* spans, unsigned count, unsigned sector,
                                 size_t limit) const {
    const auto address = reinterpret_cast<uintptr_t>(base);
    if (!base || bytes > UINTPTR_MAX - address || !spans || !count || count > read_span_limit ||
        !sector || spans[0].offset % sector)
        return {};

    // A sparse file may start with a hole in this window. Only combine
    // actual data, and never bridge a hole in the middle of the output.
    const auto first = reinterpret_cast<uintptr_t>(spans[0].data);
    if (first < address || first - address >= bytes)
        return {};
    const auto available = bytes - (first - address);
    if (limit > available)
        limit = available;
    ReadSpan run{spans[0].offset, spans[0].data, 0};
    for (unsigned i = 0; i < count; ++i) {
        const auto& s = spans[i];
        if (!s.bytes || s.bytes > limit - run.bytes || s.bytes % sector ||
            s.offset != run.offset + run.bytes || s.bytes > UINT64_MAX - s.offset ||
            reinterpret_cast<uintptr_t>(s.data) != first + run.bytes)
            return {};
        run.bytes += s.bytes;
    }
    return run;
}

Error read_scattered(const Device& device, const ReadSpan* spans, unsigned count, void* scratch,
                     size_t capacity, unsigned depth, const WriteOwner* owner,
                     void (*copy)(void*, const void*, size_t), Service service) {
    return detail::range_pipeline<false>(device, spans, count, scratch, capacity, depth, owner,
                                         copy, service);
}
}
