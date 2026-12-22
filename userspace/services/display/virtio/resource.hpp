// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "control.hpp"

namespace tunix::display::virtio {
/** One host 2D resource. The owner serializes lifecycle commands, supplies
 * unique fences, and keeps its DMA lease pinned through acknowledged detach.
 * execute() returns true only for a matching successful fenced completion.
 * Unknown ownership requires whole-device reset before reuse. */
class Resource2D {
    enum class State { empty, attached, uncertain, retired };
    State state_{State::empty};
    Mode mode_{};
    uint32_t id_{};
    uint64_t stride_{}, bytes_{};

    bool uncertain() {
        state_ = State::uncertain;
        return false;
    }

public:
    Resource2D() = default;
    Resource2D(const Resource2D&) = delete;
    Resource2D& operator=(const Resource2D&) = delete;

    bool indeterminate() const {
        return state_ == State::uncertain;
    }

    template <class Owner>
    bool prepare(Owner& owner, Mode mode, uint32_t resource, uint64_t iova, uint64_t bytes) {
        if (state_ != State::empty)
            return false;
        const uint64_t stride = uint64_t(mode.width) * 4;
        const auto create_fence = owner.fence();
        const auto attach_fence = owner.fence();
        Create create;
        Attach attach;
        if (!create_fence || !attach_fence ||
            !prepare_resource(mode, stride, bytes, resource, iova, create_fence, attach_fence,
                              create, attach))
            return false;
        if (!owner.execute(create))
            return owner.definite_refusal() ? false : uncertain();
        if (!owner.execute(attach)) {
            // CREATE succeeded, but a fenced ATTACH refusal left no DMA alias.
            // Retire the private ID before returning its extent to the arena.
            if (!owner.definite_refusal())
                return uncertain();
            const auto destroy = owner.fence();
            if (!destroy || !owner.execute(unref(resource, destroy)))
                return uncertain();
            state_ = State::retired;
            return false;
        }
        state_ = State::attached;
        mode_ = mode;
        id_ = resource;
        stride_ = stride;
        bytes_ = bytes;
        return true;
    }

    enum class Switch { committed, refused, unknown };

    /** The previous resource stays attached until this switch is confirmed.
     * A fenced refusal before selection leaves it visible. After selection,
     * a failed flush cannot establish the state of the new output. */
    template <class Owner> Switch switch_to(Owner& owner, unsigned output) {
        const Damage whole{0, 0, mode_.width, mode_.height};
        Transfer upload;
        const auto token = owner.fence();
        if (state_ != State::attached || !token ||
            !transfer(mode_, stride_, bytes_, id_, whole, token, upload))
            return Switch::refused;
        if (!owner.execute(upload))
            return owner.definite_refusal() ? Switch::refused : Switch::unknown;
        const auto select = owner.fence();
        if (!select || !owner.execute(set_scanout(output, mode_, id_, select)))
            return select && owner.definite_refusal() ? Switch::refused : Switch::unknown;
        const auto refresh = owner.fence();
        return refresh && owner.execute(flush(id_, whole, refresh)) ? Switch::committed
                                                                    : Switch::unknown;
    }

    /** Upload initial pixels before switching the output. Following a
     * successful switch, refreshes transfer only the requested rectangle. */
    template <class Owner>
    bool present(Owner& owner, unsigned output, Damage damage, bool switch_scanout) {
        if (state_ != State::attached || !inside(mode_, damage) ||
            (switch_scanout && (damage.width != mode_.width || damage.height != mode_.height)))
            return false;
        Transfer upload;
        const auto fence = owner.fence();
        if (!fence || !transfer(mode_, stride_, bytes_, id_, damage, fence, upload))
            return false;
        if (!owner.execute(upload))
            return uncertain();
        if (switch_scanout) {
            const auto select = owner.fence();
            if (!select || !owner.execute(set_scanout(output, mode_, id_, select)))
                return uncertain();
        }
        const auto refresh = owner.fence();
        if (!refresh || !owner.execute(flush(id_, damage, refresh)))
            return uncertain();
        return true;
    }

    /** Update a private snapshot of dirty rectangles on the current front.
     * Validate the entire list before publication. Only dirty pixels cross
     * the DMA boundary. Keep widely separated damage rectangles separate. */
    template <class Owner>
    bool refresh(Owner& owner, const Damage* damage, size_t count,
                 const unsigned* select = nullptr) {
        if (state_ != State::attached || !damage || !count)
            return false;
        uint32_t left = mode_.width, top = mode_.height, right = 0, bottom = 0;
        uint64_t dirty_pixels = 0;
        for (size_t i = 0; i < count; ++i) {
            const auto r = damage[i];
            if (!inside(mode_, r))
                return false;
            const uint64_t area = uint64_t(r.width) * r.height;
            dirty_pixels += area < UINT64_MAX - dirty_pixels ? area : UINT64_MAX - dirty_pixels;
            if (r.x < left)
                left = r.x;
            if (r.y < top)
                top = r.y;
            if (r.x + r.width > right)
                right = r.x + r.width;
            if (r.y + r.height > bottom)
                bottom = r.y + r.height;
        }
        size_t index = 0;
        if (!owner.template batch<Transfer>(count, [&](Transfer& upload, uint64_t token) {
                return token &&
                       transfer(mode_, stride_, bytes_, id_, damage[index++], token, upload);
            }))
            return uncertain();
        if (select) {
            // Untouched pixels already reside in this resource. Changing the
            // scanout can nevertheless change every visible pixel.
            const auto flip = owner.fence();
            if (!flip || !owner.execute(set_scanout(*select, mode_, id_, flip)))
                return uncertain();
            const auto token = owner.fence();
            return token && owner.execute(flush(id_, {0, 0, mode_.width, mode_.height}, token))
                       ? true
                       : uncertain();
        }
        const Damage bounds{left, top, right - left, bottom - top};
        if (uint64_t(bounds.width) * bounds.height > dirty_pixels) {
            index = 0;
            if (!owner.template batch<Flush>(count, [&](Flush& cmd, uint64_t token) {
                    cmd = flush(id_, damage[index++], token);
                    return token != 0;
                }))
                return uncertain();
            return true;
        }
        const auto token = owner.fence();
        if (!token || !owner.execute(flush(id_, bounds, token)))
            return uncertain();
        return true;
    }

    /** G1's output owner must first disable or replace every scanout using
     * this resource. Never unbind by output number here: on resize the output
     * already shows the replacement surface. */
    template <class Owner> bool retire(Owner& owner) {
        if (state_ != State::attached)
            return false;
        const auto release = owner.fence();
        if (!release || !owner.execute(detach(id_, release)))
            return uncertain();
        const auto destroy = owner.fence();
        if (!destroy || !owner.execute(unref(id_, destroy)))
            return uncertain();
        state_ = State::retired;
        return true;
    }
};
}
