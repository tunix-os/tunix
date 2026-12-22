// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "kernel/include/kernel/nic_queue_layout.hpp"
#include "include/tunix/nic_queue.h"
#include <assert.h>
#include <stdio.h>
using namespace kernel::ipc::nic_layout;

int main() {
    for (unsigned entries = TU_NIC_QUEUE_MIN_ENTRIES; entries <= TU_NIC_QUEUE_MAX_ENTRIES;
         entries *= 2) {
        size_t total[2]{};
        for (unsigned i = 0; i < 6; ++i) {
            assert(object(i) < 2 && !(offset(entries, i) & 4095));
            assert(offset(entries, i) + extent(entries, i) <= bytes(entries));
            total[object(i)] += extent(entries, i);
            for (unsigned j = 0; j < i; ++j) {
                if (object(i) != object(j)) {
                    assert(network_writes(i) != network_writes(j));
                    continue;
                }
                assert(network_writes(i) == network_writes(j));
                assert(offset(entries, i) >= offset(entries, j) + extent(entries, j) ||
                       offset(entries, j) >= offset(entries, i) + extent(entries, i));
            }
        }
        assert(total[0] == bytes(entries) && total[1] == bytes(entries));
    }
    puts("NIC queue layout: disjoint components and uniform write authority per backing passed");
}
