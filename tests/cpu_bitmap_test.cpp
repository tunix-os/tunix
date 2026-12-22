// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_bitmap.hpp>
#include <cassert>
#include <thread>

int main() {
    kernel::x86::CpuBitmap members;
    assert(members.configure(130));
    assert(members.single_cpu() == UINT32_MAX && !members.contains(191));
    members.set(129);
    assert(members.single_cpu() == 129 && members.contains(129));
    members.set(1);
    assert(members.single_cpu() == UINT32_MAX);
    members.clear(129);
    members.clear(1);
    std::thread even([&] {
        for (unsigned i = 0; i < 130; i += 2)
            members.set(i);
    });
    for (unsigned i = 1; i < 130; i += 2)
        members.set(i);
    even.join();
    assert(members.words() == 3 && members.load(0) == UINT64_MAX && members.load(1) == UINT64_MAX);
    assert(members.drain(2) == 3 && !members.load(2));
    members.clear(32);
    members.clear(65);
    assert(members.drain(0) == ~(UINT64_C(1) << 32));
    assert(members.drain(1) == ~UINT64_C(2) && !members.any());
}
