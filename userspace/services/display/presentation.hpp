#pragma once
#include "contract.hpp"
#include <string.h>

namespace tunix::display {
/** One command slot bound at enrollment to one surface and output generation.
 * One producer fills content and rectangles before release-publishing sequence.
 * The owner never stores private authority, completion, or a pointer here.
 * Rectangle capacity comes from the admitted mapping and private reservation. */
struct PresentationSlot {
    uint64_t sequence;
    uint64_t content;
    uint32_t count;
    uint32_t flags;
    static constexpr uint32_t full = 1;
};

struct PresentationSnapshot {
    uint64_t content;
    size_t count;
    bool full;
};

/// The mapping and scratch are pinned for this call. Validate only private
/// values after copying. Rechecking sequence detects a racing resubmission;
/// even a producer that rewrites fields without publishing cannot change the
/// checked rectangles used for device work.
inline Result snapshot_presentation(const PresentationSlot& slot, const Damage* wire,
                                    size_t capacity, Damage* scratch, size_t scratch_count,
                                    Mode mode, uint64_t sequence, PresentationSnapshot& result) {
    if (!sequence || __atomic_load_n(&slot.sequence, __ATOMIC_ACQUIRE) != sequence)
        return Result::stale;
    const auto content = __atomic_load_n(&slot.content, __ATOMIC_RELAXED);
    const auto count = __atomic_load_n(&slot.count, __ATOMIC_RELAXED);
    const auto flags = __atomic_load_n(&slot.flags, __ATOMIC_RELAXED);
    if (!content || (flags & ~PresentationSlot::full) ||
        ((flags & PresentationSlot::full) ? count != 0 : count == 0) ||
        count > capacity || count > scratch_count || (count && (!scratch || !wire)))
        return Result::invalid;
    for (size_t i = 0; i < count; ++i) {
        Damage r{__atomic_load_n(&wire[i].x, __ATOMIC_RELAXED),
                 __atomic_load_n(&wire[i].y, __ATOMIC_RELAXED),
                 __atomic_load_n(&wire[i].width, __ATOMIC_RELAXED),
                 __atomic_load_n(&wire[i].height, __ATOMIC_RELAXED)};
        if (!inside(mode, r))
            return Result::invalid;
        scratch[i] = r;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&slot.sequence, __ATOMIC_RELAXED) != sequence)
        return Result::stale;
    result = {content, count, bool(flags & PresentationSlot::full)};
    return Result::ok;
}

/** Trusted mapping metadata captured during enrollment. Only the client pixel
 * contents can change while the owner handles a request. The source is
 * ordinary shared RAM; only the driver sees the device-addressable back. */
struct LinearPixels {
    const uint8_t* source;
    uint8_t* backing;
    uint64_t source_stride, backing_stride;
    uint64_t source_bytes, backing_bytes;

    bool valid(Mode mode) const {
        return source && backing && fits(mode, source_stride, source_bytes) &&
               fits(mode, backing_stride, backing_bytes);
    }

    // Call only with private validated geometry. A single memcpy handles
    // packed full-width rows, including full repaint of a packed surface.
    void copy(Damage r) const {
        const uint64_t bytes = uint64_t(r.width) * 4;
        const auto* src = source + r.y * source_stride + uint64_t(r.x) * 4;
        auto* dst = backing + r.y * backing_stride + uint64_t(r.x) * 4;
        if (bytes == source_stride && bytes == backing_stride) {
            memcpy(dst, src, bytes * r.height);
            return;
        }
        for (uint32_t row = 0; row < r.height; ++row)
            memcpy(dst + row * backing_stride, src + row * source_stride, bytes);
    }
};

/** Admit one snapshotted request on the enrolled lane and copy only accepted
 * pixels. The caller owns the returned token until its completion publication;
 * it must not report device success on an indeterminate transfer. */
inline Result stage_pixels(Surface& surface, const Lease& lane,
                           const LinearPixels& pixels, const PresentationSnapshot& cmd,
                           const Damage* damage, uint64_t& token) {
    const Mode mode = surface.mode();
    if (!pixels.valid(mode))
        return Result::invalid;
    const auto status = surface.submit(lane, cmd.full, damage, cmd.count, cmd.content, token);
    if (status != Result::ok)
        return status;
    // Virtio can lend a process-bound pixel range directly. A successful
    // admission still requires the normal device transfer and release fence.
    if (pixels.source == pixels.backing && pixels.source_stride == pixels.backing_stride)
        return Result::ok;
    if (cmd.full)
        pixels.copy({0, 0, mode.width, mode.height});
    else
        for (size_t i = 0; i < cmd.count; ++i)
            pixels.copy(damage[i]);
    return Result::ok;
}
}
