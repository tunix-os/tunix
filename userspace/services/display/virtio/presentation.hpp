#pragma once
#include "../presentation.hpp"
#include "resource.hpp"

namespace tunix::display::virtio {
/** Owner of an enrolled presentation lane. A direct renderer writes the
 * admitted DMA pixel range; separate rendering memory requires a damage copy.
 * The dispatcher supplies a private scratch reservation per active worker.
 * Release is published only after fenced device success. Peer loss after
 * submission leaves device backing pinned in the kernel grant. */
class PresentationLane {
    const Lease& authority_;
    Surface surface_;
    Resource2D& resource_;
    LinearPixels pixels_;
    uint64_t accepted_{};
    bool uncertain_{};
public:
    PresentationLane(const Lease& lane, const Lease& renderer, Mode mode,
                     Resource2D& resource, LinearPixels pixels)
        : authority_(lane), surface_(lane, renderer, mode), resource_(resource), pixels_(pixels) {}

    enum class Outcome { completed, refused, device_uncertain };
    template<class Owner>
    Outcome present(Owner& owner, const PresentationSlot& slot, const Damage* wire,
                    size_t capacity, Damage* scratch, size_t scratch_count, uint64_t sequence,
                    uint64_t& release, Result& admission, const unsigned* select_output = nullptr) {
        if (uncertain_)
            return Outcome::device_uncertain;
        if (accepted_ == UINT64_MAX || sequence != accepted_ + 1) {
            admission = accepted_ == UINT64_MAX ? Result::exhausted : Result::stale;
            return Outcome::refused;
        }
        PresentationSnapshot request{};
        const auto mode = surface_.mode();
        admission = snapshot_presentation(slot, wire, capacity, scratch, scratch_count, mode,
                                          sequence, request);
        if (admission != Result::ok)
            return Outcome::refused;
        uint64_t token{};
        admission = stage_pixels(surface_, authority_, pixels_, request, scratch, token);
        if (admission != Result::ok)
            return Outcome::refused;
        accepted_ = sequence;
        const Damage whole{0, 0, mode.width, mode.height};
        const bool uploaded = select_output ?
            request.full && resource_.present(owner, *select_output, whole, true) :
            resource_.refresh(owner, request.full ? &whole : scratch, request.full ? 1 : request.count);
        if (!uploaded || !surface_.retired(token)) {
            uncertain_ = true;
            return Outcome::device_uncertain;
        }
        release = token;
        return Outcome::completed;
    }

    bool collected(uint64_t token) { return surface_.collect(authority_, token); }
};
}
