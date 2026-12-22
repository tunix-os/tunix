// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_range.hpp>

namespace kernel::block {
Error write_scattered(const Device& device, const WriteSpan* spans, unsigned count, void* scratch,
                      size_t capacity, unsigned depth, const WriteOwner* owner,
                      void (*copy)(void*, const void*, size_t)) {
    return detail::range_pipeline<true>(device, spans, count, scratch, capacity, depth, owner, copy,
                                        Service::ordinary);
}
}
