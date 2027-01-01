// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "../edid/identity.hpp"
#include <stdlib.h>

namespace tunix::display::virtio {

/** GET_DISPLAY_INFO supplies a preferred size. EDID can suggest additional
 * virtual front sizes, never a programmable refresh rate. Keep this list
 * separate from the current console geometry, which can also be a custom
 * size. Prepare a replacement off to the side, then publish by exchange. */
class Viewer {
    struct Size {
        uint32_t width, height;
        bool operator==(const Size&) const = default;
    };

    Size* sizes_{};
    unsigned count_{};

    unsigned find(Size size) const {
        for (unsigned i = 0; i < count_; ++i)
            if (sizes_[i] == size)
                return i;
        return count_;
    }

public:
    uint32_t width_mm{}, height_mm{};
    uint64_t identity{};

    Viewer() = default;
    Viewer(const Viewer&) = delete;
    Viewer& operator=(const Viewer&) = delete;

    ~Viewer() {
        free(sizes_);
    }

    /** Read a verified VirtIO EDID payload. A broken or missing extension
     * cannot prevent use of the viewer size or custom resolutions. */
    bool prepare(uint32_t width, uint32_t height, const uint8_t* data, size_t bytes,
                 uint64_t max_pixels, uint32_t texture_limit) {
        if (prepared())
            return false;
        edid::Sink sink;
        if (bytes >= edid::block_size && edid::inspect(data, sink)) {
            width_mm = sink.width_mm;
            height_mm = sink.height_mm;
            identity = edid::identity(data);
        } else {
            bytes = 0;
        }

        // Count progressive candidates before allocating. Ignore a whole
        // malformed extension, including any timings preceding the error.
        const unsigned blocks = bytes / edid::block_size;
        unsigned capacity = 1;
        auto visit = [&](auto emit) {
            for (unsigned i = 0; i < blocks && i <= sink.extensions; ++i) {
                unsigned before = count_;
                if (!edid::timings(
                        data + i * edid::block_size, i, [&](const edid::Timing& t, bool) {
                            if (!(t.flags & (edid::interlaced | edid::double_clock)) && t.width &&
                                t.height && uint64_t(t.width) * t.height <= max_pixels &&
                                (!texture_limit ||
                                 (t.width <= texture_limit && t.height <= texture_limit)))
                                emit(Size{t.width, t.height});
                            return true;
                        }))
                    count_ = before;
            }
        };
        visit([&](Size) { ++capacity; });
        sizes_ = static_cast<Size*>(malloc(capacity * sizeof(Size)));
        if (!sizes_)
            return false;
        sizes_[count_++] = {width, height};
        visit([&](Size size) {
            if (find(size) == count_)
                sizes_[count_++] = size;
        });
        return true;
    }

    bool prepared() const {
        return sizes_ != nullptr;
    }

    void adopt(Viewer& candidate) {
        free(sizes_);
        sizes_ = candidate.sizes_;
        count_ = candidate.count_;
        candidate.sizes_ = nullptr;
        candidate.count_ = 0;
        width_mm = candidate.width_mm;
        height_mm = candidate.height_mm;
        identity = candidate.identity;
    }

    /** Ordinal zero is the current front. List its size once, even if
     * it was selected via a custom request. Other IDs are revision-local. */
    uint64_t select(unsigned ordinal, uint32_t& width, uint32_t& height, uint32_t& modes) const {
        unsigned skip = find({width, height});
        modes = 1 + count_ - (skip < count_);
        if (!ordinal)
            return 1;
        if (ordinal >= modes)
            return 0;
        unsigned i = ordinal - 1;
        if (i >= skip)
            ++i;
        width = sizes_[i].width;
        height = sizes_[i].height;
        return i + 2;
    }

    bool matches(uint64_t timing, uint32_t width, uint32_t height) const {
        return timing >= 2 && timing - 2 < count_ && sizes_[timing - 2] == Size{width, height};
    }
};

} // namespace tunix::display::virtio
