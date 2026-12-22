// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <assert.h>
#include "../third_party/uacpi/source/tables.c"

void test_event_split(void) {
    for (unsigned space = 0; space <= 1; ++space) {
        struct acpi_gas src = {0}, status = {0}, enable = {0};
        src.address_space_id = space;
        src.address = space ? 0x604 : 0xfed01000;
        src.register_bit_width = 32;
        split_one_block(&src, &status, &enable);
        assert(status.address_space_id == space && enable.address_space_id == space);
        assert(status.address == src.address && enable.address == src.address + 2);
        assert(status.register_bit_width == 16 && enable.register_bit_width == 16);
        assert(!status.register_bit_offset && !enable.register_bit_offset);
    }
}
