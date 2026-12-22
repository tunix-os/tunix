// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/nvme_write_window.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel;

int main() {
    nvme::WriteWindow window;
    auto write = [](uint64_t at, unsigned count) {
        return block::Request{block::Operation::write, at, count, uint64_t(count) * 512};
    };
    assert(!window.allows(write(2048, 8)));
    assert(window.allows({block::Operation::read, 0, 8, 4096}));
    assert(window.allows({block::Operation::flush, 0, 0, 0}));
    assert(!window.open(0, 8, 10000, 512));
    assert(!window.open(2049, 8, 10000, 512));
    assert(!window.open(2048, 7, 10000, 512));
    assert(!window.open(UINT64_MAX - 7, 16, UINT64_MAX, 512));
    assert(!window.open(2048, 8, 2056, 512));
    assert(window.open(2048, 1024, 10000, 512));
    assert(!window.open(4096, 1024, 10000, 512));
    assert(window.allows(write(2048, 8)) && window.allows(write(3064, 8)));
    assert(!window.allows(write(2040, 16)) && !window.allows(write(3064, 16)));
    assert(!window.allows(write(3072, 8)) && !window.allows(write(UINT64_MAX, 8)));
    assert(!window.allows(write(2048, 0)));
    const uint8_t bytes[16]{0x01, 0xab};
    assert(nvme::identity_matches(bytes, "01ab0000000000000000000000000000"));
    assert(!nvme::identity_matches(bytes, "01a"));
    assert(!nvme::identity_matches(bytes, "01ab00000000000000000000000000000"));
    assert(!nvme::identity_matches(bytes, "01ac0000000000000000000000000000"));
    puts("PASS: closed/one-shot partition window, bounds, overflow and exact identities");
}
