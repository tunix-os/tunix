// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/memory.hpp>

namespace kernel::memory {
/** Exclusive reservation of 2^order naturally aligned physical frames.
 *
 * The allocator retains independent ownership bits for every base page.
 * A caller may transfer a prefix to descriptors as it prepares a mapping,
 * or transfer the entire run. Failure automatically returns the unused
 * suffix. The recipient owns retirement of already transferred frames.
 * No page table or implicit pin is created here. Contents are uninitialized.
 */
class Folio {
    PageAllocator& allocator_;
    uint64_t physical_;
    size_t remaining_;

public:
    explicit Folio(unsigned order, PageAllocator& allocator = pages)
        : allocator_(allocator), physical_(allocator.try_folio(order)),
          remaining_(physical_ ? size_t(1) << order : 0) {}

    Folio(const Folio&) = delete;
    Folio& operator=(const Folio&) = delete;

    ~Folio() {
        if (remaining_ && !allocator_.release(physical_, remaining_))
            __builtin_trap();
    }

    explicit operator bool() const {
        return remaining_ != 0;
    }

    uint64_t physical() const {
        return remaining_ ? physical_ : 0;
    }

    size_t size() const {
        return remaining_;
    }

    /// Transfer a contiguous prefix. Zero means an empty or oversized request.
    uint64_t take(size_t frames = 1) {
        if (!frames || frames > remaining_)
            return 0;
        const auto first = physical_;
        remaining_ -= frames;
        physical_ += frames * page_size;
        return first;
    }
};
}
