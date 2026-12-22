// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::usb {
// Byte spans only: USB descriptors are unaligned, little-endian wire data.
// A failed walk is terminal. Never publish a partially parsed configuration.
struct Descriptor {
    const uint8_t* bytes = nullptr;
    uint8_t length = 0, type = 0;
};
enum class Walk { descriptor, end, malformed };

class DescriptorCursor {
public:
    DescriptorCursor(const uint8_t* bytes, size_t length) : bytes_(bytes), size_(length) {}

    Walk next(Descriptor& out) {
        out = {};
        if (failed_)
            return Walk::malformed;
        if (at_ == size_)
            return Walk::end;
        if (!bytes_ || size_ - at_ < 2 || bytes_[at_] < 2 || bytes_[at_] > size_ - at_) {
            failed_ = true;
            return Walk::malformed;
        }
        out = {bytes_ + at_, bytes_[at_], bytes_[at_ + 1]};
        at_ += out.length;
        return Walk::descriptor;
    }

private:
    const uint8_t* bytes_;
    size_t size_, at_ = 0;
    bool failed_ = false;
};
}
