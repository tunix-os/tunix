// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "../../services/display/output_channel.hpp"
#include "../../../data/driver-sdk/include/tunix/driver/display_pixels.hpp"
#include <tunix/display_layout.h>
#include <tunix/display_surface.h>
#include <sys/ioctl.h>
#include <stdlib.h>

namespace {
using namespace tunix::display;

struct Binding {
    tunix_intel_display surface{};

    bool allocate(unsigned operation, uint64_t bytes) {
        surface = request(operation);
        surface.bytes = bytes;
        return ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &surface) == 0;
    }

    int reset() {
        if (!surface.identity)
            return 0;
        auto release = request(TU_INTEL_DISPLAY_RELEASE);
        release.identity = surface.identity;
        if (ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &release))
            return errno;
        surface = {};
        return 0;
    }

    ~Binding() {
        if (reset())
            _exit(1);
    }
};

/** Userspace-owned staging and damage state for one scanout generation.
 * Only its two private BIND surfaces can be installed in the Intel plane. */
class Frame {
    struct WriteSpan {
        uint64_t end{}, begin{};

        void include(uint64_t first, uint64_t last) {
            if (!end || first < begin)
                begin = first;
            if (last > end)
                end = last;
        }
    };

    Binding staging_, scanout_[2];
    uint64_t command_{}, bytes_{}, epoch_{};
    size_t capacity_{};
    Damage* scratch_{};
    unsigned front_{};
    WriteSpan dirty_[2]{};

    void copy(unsigned index, const PresentationSnapshot& snap) {
        const LinearPixels pixels{reinterpret_cast<const uint8_t*>(staging_.surface.address),
                                  reinterpret_cast<uint8_t*>(scanout_[index].surface.address),
                                  timing.pitch,
                                  timing.pitch,
                                  command_,
                                  command_};
        const auto update = [&](Damage damage) {
            pixels.copy(damage);
            const auto first = uint64_t(damage.y) * timing.pitch + uint64_t(damage.x) * 4;
            const auto end =
                first + uint64_t(damage.height - 1) * timing.pitch + uint64_t(damage.width) * 4;
            dirty_[index].include(first, end);
        };
        if (snap.full) {
            update({0, 0, timing.width, timing.height});
        } else {
            for (size_t i = 0; i < snap.count; ++i)
                update(scratch_[i]);
        }
    }

public:
    tunix_intel_mode timing{};
    uint64_t id{}, revision{}, transfer{};

    void reset() {
        // Revoke staging before releasing driver-owned scanout.
        if (staging_.reset() || scanout_[0].reset() || scanout_[1].reset())
            _exit(1);
        free(scratch_);
        scratch_ = nullptr;
        transfer = 0;
        front_ = 0;
        dirty_[0] = dirty_[1] = {};
    }

    ~Frame() {
        reset();
    }

    int prepare(int fd, const tunix_intel_mode& mode, uint64_t command_pages, uint64_t epoch) {
        constexpr uint64_t page = 4096;
        timing = mode;
        epoch_ = epoch;
        const auto pixels = uint64_t(mode.pitch) * mode.height;
        command_ = (pixels + page - 1) & ~(page - 1);
        if (!command_pages || command_pages > (UINT64_MAX - command_) / page)
            return EINVAL;
        bytes_ = command_ + command_pages * page;
        if (!staging_.allocate(TU_INTEL_DISPLAY_STAGING, bytes_) ||
            !scanout_[0].allocate(TU_INTEL_DISPLAY_BIND, command_) ||
            !scanout_[1].allocate(TU_INTEL_DISPLAY_BIND, command_))
            return errno;

        capacity_ = (bytes_ - command_ - sizeof(PresentationSlot)) / sizeof(Damage);
        scratch_ = static_cast<Damage*>(malloc(capacity_ * sizeof(Damage)));
        if (!scratch_)
            return ENOMEM;
        tunix_display_surface loan{
            1, sizeof(loan), TU_DISPLAY_OFFER, fd, staging_.surface.identity, bytes_, 0, 0};
        if (ioctl(0, TU_DISPLAY_SURFACE_IOCTL, &loan))
            return errno;
        transfer = loan.identity;
        return 0;
    }

    bool offer(int fd, int submit_fd = -1) const {
        tunix_display_linear_offer offer{
            {{TU_DISPLAY_LINEAR_SESSION, 0, transfer, command_, bytes_}, timing.pitch, 0},
            TU_DISPLAY_XRGB8888,
            0,
            0};
        return ::service::control::send(fd, &offer, sizeof(offer), submit_fd) == sizeof(offer);
    }

    bool present(uint64_t sequence, bool switch_mode, unsigned& status) {
        const auto* slot =
            reinterpret_cast<const PresentationSlot*>(staging_.surface.address + command_);
        const auto* damage = reinterpret_cast<const Damage*>(slot + 1);
        PresentationSnapshot snapshot{};
        const Mode mode{epoch_, timing.width, timing.height};
        if (snapshot_presentation(*slot, damage, capacity_, scratch_, capacity_, mode, sequence,
                                  snapshot) != Result::ok ||
            ((switch_mode || sequence == 1) && !snapshot.full))
            return false;

        const auto back = front_ ^ 1;
        copy(back, snapshot);
        const auto identity = scanout_[back].surface.identity;
        if (switch_mode) {
            auto mode = timing;
            if (id == 1)
                mode = {TUNIX_INTEL_MODE_VERSION,
                        sizeof(mode),
                        TU_INTEL_MODE_SET_FIRMWARE,
                        0,
                        identity,
                        0,
                        0,
                        0,
                        0,
                        0,
                        0,
                        0,
                        0,
                        0,
                        0};
            else {
                mode.operation = TU_INTEL_MODE_SET;
                mode.identity = identity;
            }
            if (ioctl(0, TUNIX_INTEL_MODE_IOCTL, &mode)) {
                if (errno == EIO)
                    _exit(1); // Kernel retains both surfaces after uncertain retirement.
                status = errno;
                return true;
            }
        } else {
            auto flip = request(TU_INTEL_DISPLAY_ARM_DIRTY);
            flip.identity = identity;
            flip.offset = dirty_[back].begin;
            flip.bytes = dirty_[back].end - dirty_[back].begin;
            if (ioctl(0, TUNIX_INTEL_DISPLAY_IOCTL, &flip))
                _exit(1);
        }
        dirty_[back] = {};
        // Keep the displaced buffer current before returning staging to the
        // producer. Neither the submit page nor the pixel loan is scanout DMA.
        copy(front_, snapshot);
        front_ = back;
        status = 0;
        return true;
    }
};

}
