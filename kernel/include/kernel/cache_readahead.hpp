// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::cache {
/** Bounded object-relative stream predictor; caller serializes observe/issued with its
 * backing index. Small metadata probes do not disturb a full-page data stream.
 * A plan grants no authority: the caller validates the media epoch and pins the
 * backing before enqueueing. @see @ref md_docs_2vm-cache "Cache contracts" */
struct Readahead {
    static constexpr uint64_t page_bytes = 4096;
    static constexpr unsigned maximum = 64;

    struct Range {
        uint64_t first = 0; ///< Logical object page, not byte offset.
        unsigned pages = 0; ///< Zero means no speculation is useful.
    };

    Range observe(uint64_t start, uint64_t end, uint64_t limit, unsigned maximum_pages,
                  bool eager = false) {
        if (start >= end || start % page_bytes || end % page_bytes || end > limit || !maximum_pages)
            return {};
        const unsigned cap = maximum_pages < maximum ? maximum_pages : maximum;
        const bool sequential = seen && start == previous_end;
        previous_end = end;
        seen = true;
        window = eager ? cap : sequential ? window * 2 : 1;
        if (window > cap)
            window = cap;
        if (!sequential)
            horizon = end;
        if (!sequential && !eager)
            return {};
        // Extend only once consumption reaches the latter half of the window.
        // This avoids sixteen nearly identical jobs for sixteen demand reads.
        if (horizon > end && (horizon - end) / page_bytes > window / 2)
            return {};
        const uint64_t first = horizon > end ? horizon : end;
        if (first >= limit)
            return {};
        const auto available = (limit - first) / page_bytes;
        return {first / page_bytes, unsigned(available < window ? available : window)};
    }

    /// Advance only for an accepted plan; dropped queue admission reserves nothing.
    void issued(Range range) {
        horizon = (range.first + range.pages) * page_bytes;
    }

    /** Extra full pages to fold into a synchronous miss. For this policy
     * only misses reach the predictor. Expect the next one after the whole
     * transfer. A short fill simply restarts prediction at the next miss.
     * Use a separate stream from callers of observe()/issued(). */
    unsigned merge_miss(uint64_t start, uint64_t end, uint64_t limit, unsigned maximum_pages) {
        const Range plan = observe(start, end, limit, maximum_pages);
        if (plan.pages) {
            issued(plan);
            previous_end = horizon;
        }
        return plan.pages;
    }

private:
    uint64_t previous_end = 0, horizon = 0;
    unsigned window = 1;
    bool seen = false;
};
}
