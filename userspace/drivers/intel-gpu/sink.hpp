// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "../../services/display/edid/identity.hpp"
#include <sys/ioctl.h>
#include <stdlib.h>
#include <time.h>

namespace {

/** The sink catalog describes advertised timings. The presentation provider
 * may offer a subset after checking its link, clock and scanout resources. */
class SinkCatalog {
    using Timing = tunix::display::edid::Timing;

    struct Mode {
        Timing timing;
        bool preferred;
        tunix_intel_mode scanout;
    };

    Mode* modes_{};
    size_t count_{}, capacity_{};
    tunix_intel_edid base_{};
    bool complete_{}, inherited_preferred_{};

    static bool read_base(int fd, tunix_intel_edid& base, tunix::display::edid::Sink& sink) {
        base = {TUNIX_INTEL_EDID_VERSION, sizeof(base), 0, 0, {}};
        return ioctl(fd, TUNIX_INTEL_EDID_IOCTL, &base) == 0 &&
               tunix::display::edid::inspect(base.data, sink);
    }

    bool insert(const Timing& timing, bool preferred) {
        for (size_t i = 0; i < count_; ++i) {
            if (modes_[i].timing == timing) {
                modes_[i].preferred |= preferred;
                return true;
            }
        }
        if (count_ == capacity_) {
            if (capacity_ > SIZE_MAX / sizeof(Mode) / 2)
                return false;
            const auto capacity = capacity_ ? capacity_ * 2 : 8;
            auto* entries = static_cast<Mode*>(realloc(modes_, capacity * sizeof(Mode)));
            if (!entries)
                return false;
            modes_ = entries;
            capacity_ = capacity;
        }
        modes_[count_++] = {timing, preferred, {}};
        return true;
    }

public:
    tunix::display::edid::Sink dimensions{};

    SinkCatalog() = default;
    SinkCatalog(const SinkCatalog&) = delete;
    SinkCatalog& operator=(const SinkCatalog&) = delete;

    ~SinkCatalog() {
        free(modes_);
    }

    /** Give the startup probe a deadline so the provider can publish the
     * inherited mode before init's readiness timeout. The watcher retries
     * the whole snapshot without that startup deadline. */
    bool probe(int fd, const timespec* deadline = nullptr) {
        namespace edid = tunix::display::edid;
        if (!read_base(fd, base_, dimensions))
            return false;
        const auto visitor = [this](const Timing& timing, bool preferred) {
            return insert(timing, preferred);
        };
        if (!edid::timings(base_.data, 0, visitor))
            return false;
        for (unsigned i = 1; i <= dimensions.extensions; ++i) {
            timespec now{};
            if (deadline &&
                (clock_gettime(CLOCK_MONOTONIC, &now) || now.tv_sec > deadline->tv_sec ||
                 (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec)))
                return false;
            tunix_intel_edid extension{TUNIX_INTEL_EDID_VERSION, sizeof(extension), i, 0, {}};
            if (ioctl(fd, TUNIX_INTEL_EDID_IOCTL, &extension) == 0 &&
                !edid::timings(extension.data, i, visitor))
                return false;
        }
        // Recheck the base identity after reading extensions. An unplug or
        // replacement during sampling must leave the inherited mode usable.
        complete_ = !dimensions.extensions || presence(fd) == Presence::same;
        return complete_;
    }

    enum class Presence { unavailable, absent, same, different };

    Presence presence(int fd) const {
        tunix_intel_edid sample{};
        tunix::display::edid::Sink extent;
        errno = 0;
        if (!read_base(fd, sample, extent))
            return errno == ENODEV ? Presence::unavailable : Presence::absent;
        return __builtin_memcmp(sample.data, base_.data, sizeof(sample.data)) ? Presence::different
                                                                              : Presence::same;
    }

    uint64_t identity() const {
        return complete_ ? tunix::display::edid::identity(base_.data) : 0;
    }

    bool complete() const {
        return complete_;
    }

    void exchange(SinkCatalog& other) {
        auto* modes = modes_;
        auto count = count_;
        auto capacity = capacity_;
        auto base = base_;
        auto extent = dimensions;
        auto complete = complete_;
        auto preferred = inherited_preferred_;
        modes_ = other.modes_;
        count_ = other.count_;
        capacity_ = other.capacity_;
        base_ = other.base_;
        dimensions = other.dimensions;
        complete_ = other.complete_;
        inherited_preferred_ = other.inherited_preferred_;
        other.modes_ = modes;
        other.count_ = count;
        other.capacity_ = capacity;
        other.base_ = base;
        other.dimensions = extent;
        other.complete_ = complete;
        other.inherited_preferred_ = preferred;
    }

    void qualify() {
        if (!complete_)
            return;

        tunix_intel_mode initial{};
        initial.version = TUNIX_INTEL_MODE_VERSION;
        initial.size = sizeof(initial);
        initial.operation = TU_INTEL_MODE_GET_FIRMWARE;
        const bool inherited = ioctl(0, TUNIX_INTEL_MODE_IOCTL, &initial) == 0;
        for (size_t i = 0; i < count_; ++i) {
            auto& entry = modes_[i];
            const auto& t = entry.timing;
            if (t.flags & (tunix::display::edid::interlaced | tunix::display::edid::double_clock))
                continue;
            if (inherited &&
                t == Timing{initial.clock_khz, initial.width, initial.hsync_start,
                            initial.hsync_end, initial.htotal, initial.height, initial.vsync_start,
                            initial.vsync_end, initial.vtotal, initial.flags}) {
                inherited_preferred_ |= entry.preferred;
                continue;
            }
            auto test = tunix_intel_mode{TUNIX_INTEL_MODE_VERSION,
                                         sizeof(tunix_intel_mode),
                                         TU_INTEL_MODE_CHECK,
                                         t.flags,
                                         0,
                                         t.clock_khz,
                                         0,
                                         t.width,
                                         t.hsync_start,
                                         t.hsync_end,
                                         t.htotal,
                                         t.height,
                                         t.vsync_start,
                                         t.vsync_end,
                                         t.vtotal};
            if (!ioctl(0, TUNIX_INTEL_MODE_IOCTL, &test))
                entry.scanout = test;
        }
    }

    size_t size() const {
        return complete_ ? count_ : 0;
    }

    bool inherited_preferred() const {
        return inherited_preferred_ || !admitted();
    }

    unsigned admitted() const {
        unsigned result = 0;
        for (size_t i = 0; i < size(); ++i)
            result += modes_[i].scanout.pitch != 0;
        return result;
    }

    bool candidate(size_t i, tunix_intel_mode& mode, bool& preferred) const {
        if (i >= size() || !modes_[i].scanout.pitch)
            return false;
        mode = modes_[i].scanout;
        preferred = modes_[i].preferred;
        return true;
    }

    uint32_t refresh(size_t i) const {
        return modes_[i].timing.refresh_mhz();
    }

#if TUNIX_INTEL_DISPLAY_TEST
    void report() const {
        dprintf(1, "intel-gpu-drv: EDID candidates=%zu sink=%ux%u mm extensions=%u\n", count_,
                dimensions.width_mm, dimensions.height_mm, dimensions.extensions);
        for (size_t i = 0; i < count_; ++i) {
            const auto& entry = modes_[i];
            dprintf(1, "intel-gpu-drv: EDID %ux%u refresh=%u mHz clock=%u kHz%s\n",
                    entry.timing.width, entry.timing.height, entry.timing.refresh_mhz(),
                    entry.timing.clock_khz, entry.preferred ? " preferred" : "");
        }
    }
#endif
};

}
