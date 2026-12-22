// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/descriptor.hpp>
#include <kernel/usb/transport.hpp>
#include <initializer_list>
#include <cassert>
#include <cstdio>
using namespace kernel::usb;

int main() {
    const uint8_t valid[]{9, 2, 18, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 0, 3, 1, 1, 0};
    Descriptor d;
    DescriptorCursor all(valid, sizeof(valid));
    assert(all.next(d) == Walk::descriptor && d.type == 2 && d.length == 9);
    assert(all.next(d) == Walk::descriptor && d.type == 4 && d.bytes == valid + 9);
    assert(all.next(d) == Walk::end && !d.bytes);
    for (size_t n = 1; n < sizeof(valid); ++n) {
        if (n == 9)
            continue;
        DescriptorCursor cut(valid, n);
        Walk status;
        do {
            status = cut.next(d);
        } while (status == Walk::descriptor);
        assert(status == Walk::malformed && !d.bytes);
        assert(cut.next(d) == Walk::malformed);
    }
    for (uint8_t length : {uint8_t(0), uint8_t(1), uint8_t(3), uint8_t(255)}) {
        uint8_t bad[]{length, 4};
        DescriptorCursor cut(bad, 2);
        assert(cut.next(d) == Walk::malformed);
    }
    DescriptorCursor missing(nullptr, 2);
    assert(missing.next(d) == Walk::malformed);
    puts("PASS: USB descriptor boundaries and terminal malformed state");
}
