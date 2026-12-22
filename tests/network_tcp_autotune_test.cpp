// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/tcp/receive_autotune.hpp"
#include <assert.h>
#include <stdio.h>
using network::tcp::ReceiveAutotune;

int main() {
    ReceiveAutotune a;
    assert(!a.input(1, 10, 65535, 65535, 1048576, 1)); // No armed interval.
    a.output(0, 0); // Zero is a legitimate native monotonic timestamp.
    assert(!a.input(1, 0, 65535, 65535, 1048576, 1)); // No measured RTT.
    assert(!a.input(2, 10, 30000, 65535, 1048576, 1));
    assert(a.input(6, 10, 1, 65535, 1048576, 1) == 98302);
    assert(!a.input(7, 10, 65535, 65535, 1048576, 2)); // Must rearm on output.
    a.output(8, 2);
    assert(!a.input(9, 10, 30000, 65535, 1048576, 2));
    assert(!a.input(14, 10, 1, 65535, 1048576, 2)); // Reader made no progress.
    a.output(15, 2);
    assert(!a.input(16, 10, 30000, 65535, 80000, 3));
    assert(a.input(21, 10, 1, 65535, 80000, 3) == 80000); // Ceiling clamp.
    a.output(22, 3);
    assert(!a.input(23, 10, 1, 65535, 1048576, 4));
    assert(!a.input(28, 10, 1, 65535, 1048576, 4)); // Sparse stream.
    a.output(29, 4);
    assert(!a.input(30, 10, 50000, 65535, 65535, 5));
    assert(!a.input(35, 10, 1, 65535, 65535, 5)); // Already at ceiling.
    puts("TCP receive autotune: RTT intervals, reader progress and growth bounds passed");
}
